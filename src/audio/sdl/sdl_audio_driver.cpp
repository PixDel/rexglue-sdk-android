/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/audio/output_tap.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/perf/counter.h>
#include <SDL3/SDL.h>
#if REX_PLATFORM_ANDROID
#include <sys/resource.h>
#endif

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_STRING(audio_dump_path, "", "Audio",
                      "Tests: what goes to the audio endpoint (also while muted, and the silence of "
                      "starved requests) appended to this file as raw interleaved 32-bit floats");
REXCVAR_DEFINE_INT32(audio_device_sample_frames, 0, "Audio",
                     "Samples the output asks for per request (0 = the system's choice; SDL takes 20 ms, 960 "
                     "samples, on Android). Tests the guest's frame bursts: each request lets the game render "
                     "that many 256-sample frames back to back")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
// A request of the output takes several of the guest's 256-sample frames at once (960 samples on Android, four
// frames), and each one taken let the guest make its next frame right away: four frames back to back. Giants mixes
// its sound on another thread, 1024 samples ahead in a ring of four frames, and that burst played the whole ring
// before the mixer came round to refill it: 40 % of the frames were the ones of 1024 samples before (crackling,
// Ayn Thor, 2026-11-30; on the PC the output takes 480 samples, two frames, and nothing repeated).
#if REX_PLATFORM_ANDROID
REXCVAR_DEFINE_BOOL(audio_pace_frames, true, "Audio",
#else
REXCVAR_DEFINE_BOOL(audio_pace_frames, false, "Audio",
#endif
                    "Let the guest make its frames one at a time, a frame's time apart, not as many at once as "
                    "the output took")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(audio_pace_stats, false, "Audio",
                    "Log the audio pacer's releases, hurries and late wakeups every 10 s (diagnostics)");
REXCVAR_DEFINE_STRING(audio_channels, "auto", "Audio",
                      "Output channels: auto (5.1 on a surround device, else stereo) or stereo "
                      "(always mixes 5.1 down to two channels, e.g. for headphones on an output "
                      "the system has set up as 5.1 or 7.1, which would lose the center channel)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::audio {
namespace {
std::atomic<OutputTap> g_tap{nullptr};
std::atomic<void*> g_tap_user{nullptr};
}  // namespace

void SetOutputTap(OutputTap tap, void* user) {
  g_tap_user.store(user);
  g_tap.store(tap);
}
}  // namespace rex::audio

namespace rex::audio::sdl {
namespace {
// audio_dump_path: each endpoint's samples, on its audio callback's thread, in a file of its own
// (the path, then ".1", ".2" ... in the order the endpoints first play).
void DumpSamples(const void* driver, const float* data, int bytes) {
  static std::mutex mutex;
  static std::vector<std::pair<const void*, FILE*>> files;
  const std::string& path = REXCVAR_GET(audio_dump_path);
  if (path.empty()) return;
  FILE* file = nullptr;
  {
    std::lock_guard lock(mutex);
    for (auto& [d, f] : files) {
      if (d == driver) file = f;
    }
    if (!file) {
      file = std::fopen(fmt::format("{}.{}", path, files.size() + 1).c_str(), "wb");
      files.emplace_back(driver, file);
    }
  }
  if (file) std::fwrite(data, 1, size_t(bytes), file);
}
}  // namespace

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  assert_true(frames_queued_.empty());
  assert_true(frames_unused_.empty());
}

#if REX_PLATFORM_ANDROID
// Android: the sound pauses while the app is in the background (the home button, another app in front) and goes on
// when it comes back. SDL pauses the game's loop there but not the audio device, and the title music kept playing
// with the game minimized (Ayn Thor, 2026-11-29).
bool SDLCALL SDLAudioDriver::AppStateWatch(void* userdata, SDL_Event* event) {
  auto* driver = static_cast<SDLAudioDriver*>(userdata);
  if (!driver->sdl_stream_) return true;
  if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
    SDL_PauseAudioStreamDevice(driver->sdl_stream_);
    REXAPU_INFO("audio: paused, the app is in the background");
  } else if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
    SDL_ResumeAudioStreamDevice(driver->sdl_stream_);
    REXAPU_INFO("audio: resumed, the app is in front again");
  }
  return true;
}
#endif

bool SDLAudioDriver::Initialize() {
  if (OpenDevice()) return true;
  // A PC with no sound device (nothing plugged in, a monitor without speakers, a container) must not
  // end the game: Spyro's Adventure stops with a trap when its audio client is refused (2026-12-23).
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  return StartSilent();
}

bool SDLAudioDriver::StartSilent() {
  SDL_AudioSpec spec = {};
  spec.freq = frame_frequency_;
  spec.format = SDL_AUDIO_F32LE;
  spec.channels = 2;
  sdl_device_channels_ = 2;
  sdl_stream_ = SDL_CreateAudioStream(&spec, &spec);
  if (!sdl_stream_) {
    REXAPU_ERROR("SDL_CreateAudioStream() for a silent output failed: {}", SDL_GetError());
    return false;
  }
  REXAPU_WARN("audio: no sound device, the game goes on without sound (connect one and start the "
              "game again)");
  silent_running_ = true;
  silent_thread_ = std::thread([this] { SilentLoop(); });
  return true;
}

void SDLAudioDriver::SilentLoop() {
  using Clock = std::chrono::steady_clock;
  const int len = static_cast<int>(sizeof(float) * channel_samples_ * sdl_device_channels_);
  const auto period = std::chrono::nanoseconds(1000000000ull * channel_samples_ / frame_frequency_);
  auto next = Clock::now();
  while (silent_running_) {
    SDLCallback(this, sdl_stream_, len, len);
    SDL_ClearAudioStream(sdl_stream_);
    next += period;
    // After a stop (a debugger, a sleeping PC) go on from now, not with everything missed at once.
    if (Clock::now() - next > std::chrono::milliseconds(100)) next = Clock::now();
    std::this_thread::sleep_until(next);
  }
}

bool SDLAudioDriver::OpenDevice() {
  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
  if (const int32_t frames = REXCVAR_GET(audio_device_sample_frames); frames > 0) {
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(frames).c_str());
  }

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError());
    return false;
  }
  sdl_initialized_ = true;
  pacing_ = REXCVAR_GET(audio_pace_frames);
  if (pacing_) pacer_ = std::thread([this] { PacerMain(); });

  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  desired_spec.channels = frame_channels_;
  sdl_device_channels_ = frame_channels_;
#if REX_PLATFORM_ANDROID
  // Android reports 44.1 kHz for its default output, so SDL opened the device at that rate and resampled the guest's
  // 48 kHz down, and AudioFlinger resampled it up again to the output's real 48 kHz with its plain resampler for
  // normal tracks: dull, metallic sound ("like a Super Nintendo", Ayn Thor, 2026-11-29; dumpsys media.audio_flinger:
  // the output at 48000 Hz, our track at 44100). The device is opened at the guest's rate first; the stream below
  // then plays on it unconverted.
  {
    const int guest_rate = int(frame_frequency_);
    SDL_AudioSpec device_spec = {};
    device_spec.freq = guest_rate;
    device_spec.format = SDL_AUDIO_S16LE;
    device_spec.channels = 2;
    held_device_ = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &device_spec);
    if (!held_device_) {
      REXAPU_WARN("audio: the output could not be opened at {} Hz ({}); its own rate is used", guest_rate,
                  SDL_GetError());
    }
  }
#endif
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    REXAPU_ERROR("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError());
    return false;
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}", SDL_GetError());
    return false;
  }

  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, NULL)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
  }

  // A 1-channel device gets the stereo fold too, then SDL collapses to mono.
  // Handing it a 6ch stream instead would use SDL's own downmix.
  // audio_channels = stereo folds for a surround device too: headphones on an
  // output set up as 5.1/7.1 play only front left and right, and a game that
  // puts voices on the center channel alone (Spyro's Adventure's movies) went
  // silent there.
  const bool force_stereo = REXCVAR_GET(audio_channels) == "stereo";
  if (obtained_spec.channels <= 2 || force_stereo) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    desired_spec.channels = 2;
    sdl_device_channels_ = 2;
    sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                            SDLCallback, this);
    if (!sdl_stream_) {
      REXAPU_ERROR("SDL_OpenAudioDeviceStream() stereo fallback failed: {}", SDL_GetError());
      return false;
    }
    sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
    if (!sdl_device) {
      REXAPU_ERROR("SDL_GetAudioStreamDevice() failed after stereo fallback: {}", SDL_GetError());
      return false;
    }
  }

  // How much the endpoint asks for at a time. A large buffer (Wine's and PulseAudio's can be) asks
  // for more than the default queue of guest frames holds, and the rest of every request plays as
  // silence: choppy, slow-sounding audio. The queue is made to cover two requests.
  {
    SDL_AudioSpec device_spec = {};
    int sample_frames = 0;
    if (SDL_GetAudioDeviceFormat(sdl_device, &device_spec, &sample_frames) && sample_frames > 0) {
      device_sample_frames_ = sample_frames;
      const int freq = device_spec.freq > 0 ? device_spec.freq : static_cast<int>(frame_frequency_);
      const double ours = double(sample_frames) * frame_frequency_ / freq;
      wanted_queued_frames_ = static_cast<uint32_t>(std::ceil(2.0 * ours / channel_samples_)) + 1;
    }
  }

  // The endpoint layout decides which mix the callback runs, and it is the
  // first thing worth knowing when a report says the balance is wrong on one
  // speaker setup and right on another.
  // Without the device's name: headphones often carry their owner's.
  REXAPU_INFO("audio endpoint '<name>': {} ch, {} Hz, format 0x{:04X}, {} samples per request; "
              "submitting {} ch, through {}",
              obtained_spec.channels, obtained_spec.freq,
              static_cast<uint32_t>(obtained_spec.format), device_sample_frames_,
              static_cast<int>(sdl_device_channels_),
              SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?");

#if REX_PLATFORM_ANDROID
  SDL_AddEventWatch(AppStateWatch, this);
#endif
  if (!SDL_ResumeAudioDevice(sdl_device)) {
    REXAPU_ERROR("SDL_ResumeAudioDevice() failed: {}", SDL_GetError());
    return false;
  }

  return true;
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame;
  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    if (frames_unused_.empty()) {
      output_frame = new float[frame_samples_];
    } else {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }

  std::memcpy(output_frame, input_frame, frame_samples_ * sizeof(float));

  static uint32_t sdl_submit_count = 0;
  if (sdl_submit_count < 10) {
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X} queued_count={}", frame_ptr,
                 frames_queued_.size() + 1);
    sdl_submit_count++;
  }

  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    frames_queued_.push(output_frame);
    PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(frames_queued_.size()));
  }
}

uint32_t SDLAudioDriver::wanted_queued_frames() const {
  return wanted_queued_frames_;
}

void SDLAudioDriver::ReleaseFrame() {
  if (!pacing_) {
    auto ret = semaphore_->Release(1, nullptr);
    assert_true(ret);
    return;
  }
  {
    std::lock_guard lock(pacer_mutex_);
    ++pacer_pending_;
  }
  pacer_cv_.notify_one();
}

void SDLAudioDriver::PacerMain() {
  rex::thread::set_current_thread_name("Audio Pacer");
#if REX_PLATFORM_ANDROID
  // Android's urgent audio priority (THREAD_PRIORITY_URGENT_AUDIO): a late wakeup of this thread lets frames go
  // in bursts, the game then plays its mix ring through before its mixer refills it (repeated blocks, crackle).
  const int priority_result = setpriority(PRIO_PROCESS, 0, -19);
  REXAPU_INFO("Audio pacer: urgent audio priority {}", priority_result == 0 ? "set" : "refused");
#endif
  using clock = std::chrono::steady_clock;
  const auto frame_time = std::chrono::nanoseconds(1000000000ll * channel_samples_ / frame_frequency_);
  auto next = clock::now();
  // audio_pace_stats: every 10 s, how many frames went out, how many in a hurry (behind), the most waiting at
  // once and the latest wakeup.
  const bool stats = REXCVAR_GET(audio_pace_stats);
  auto stats_since = clock::now();
  uint32_t released = 0, hurried = 0, most_pending = 0;
  double latest_ms = 0.0;
  std::unique_lock lock(pacer_mutex_);
  while (true) {
    pacer_cv_.wait(lock, [this] { return pacer_stop_ || pacer_pending_; });
    if (pacer_stop_) break;
    most_pending = std::max(most_pending, pacer_pending_);
    // Behind: twice the rate until caught up, never a burst (a burst is what made the game repeat its mix).
    const bool behind = pacer_pending_ > 2;
    --pacer_pending_;
    lock.unlock();
    semaphore_->Release(1, nullptr);
    ++released;
    hurried += behind ? 1 : 0;
    const auto now = clock::now();
    latest_ms = std::max(latest_ms, std::chrono::duration<double, std::milli>(now - next).count());
    next = std::max(next + (behind ? frame_time / 2 : frame_time), now - frame_time);
    if (next > now) std::this_thread::sleep_until(next);
    if (stats && now - stats_since >= std::chrono::seconds(10)) {
      REXAPU_INFO("Audio pacer: {} frames in 10 s, {} behind, most waiting {}, latest wakeup {:.1f} ms", released,
                  hurried, most_pending, latest_ms);
      stats_since = now;
      released = hurried = most_pending = 0;
      latest_ms = 0.0;
    }
    lock.lock();
  }
}

size_t SDLAudioDriver::queued_frames() {
  std::unique_lock<std::mutex> guard(frames_mutex_);
  return frames_queued_.size();
}

void SDLAudioDriver::Shutdown() {
  silent_running_ = false;
  if (silent_thread_.joinable()) silent_thread_.join();
  if (pacer_.joinable()) {
    {
      std::lock_guard lock(pacer_mutex_);
      pacer_stop_ = true;
    }
    pacer_cv_.notify_one();
    pacer_.join();
  }
#if REX_PLATFORM_ANDROID
  SDL_RemoveEventWatch(AppStateWatch, this);
#endif
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  if (held_device_) {
    SDL_CloseAudioDevice(held_device_);
    held_device_ = 0;
  }
  if (sdl_initialized_) {
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    sdl_initialized_ = false;
  }
  std::unique_lock<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const int sample_count =
      static_cast<int>(channel_samples_ * std::max<uint8_t>(driver->sdl_device_channels_, 1));
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  if (driver->started_) {
    const uint64_t now_ns = SDL_GetTicksNS();
    driver->largest_request_ =
        std::max(driver->largest_request_, additional_amount / (len / static_cast<int>(channel_samples_)));
    if (driver->last_request_ns_) {
      const uint64_t since = now_ns - driver->last_request_ns_;
      driver->longest_wait_ns_ = std::max(driver->longest_wait_ns_, since);
      if (since < 1000000) ++driver->requests_at_once_;
    }
    driver->last_request_ns_ = now_ns;
  }
  // Snapshot once. A change mid-callback would split the frame across two mixes.
  const StereoFold fold = GetStereoFold();
  const SurroundMix mix = GetSurroundMix();
  const float gain = GetOutputGain();
  bool starved = false;
  while (additional_amount > 0) {
    static uint32_t sdl_callback_count = 0;
    std::unique_lock<std::mutex> guard(driver->frames_mutex_);
    if (driver->frames_queued_.empty()) {
      starved = true;
      if (sdl_callback_count < 10) {
        REXAPU_DEBUG("SDLCallback: no frames queued (silence)");
        sdl_callback_count++;
      }
      std::memset(data, 0, len);
      DumpSamples(driver, data, len);
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      driver->started_ = true;
      auto buffer = driver->frames_queued_.front();
      driver->frames_queued_.pop();
      const OutputTap tap = g_tap.load();
      const bool dump = !REXCVAR_GET(audio_dump_path).empty();
      if (REXCVAR_GET(audio_mute) && !tap && !dump) {
        std::memset(data, 0, len);
      } else {
        switch (driver->sdl_device_channels_) {
          case 2:
            conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_, fold,
                                                            gain);
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_, mix,
                                                            gain);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
        if (dump) DumpSamples(driver, data, len);
        if (tap) tap(driver, data, channel_samples_, driver->sdl_device_channels_, g_tap_user.load());
        if (REXCVAR_GET(audio_mute)) std::memset(data, 0, len);
      }
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        driver->frames_unused_.push(buffer);
        break;
      }
      driver->frames_unused_.push(buffer);

      driver->ReleaseFrame();
      additional_amount -= len;
    }
  }
  SDL_stack_free(data);

  // Once a minute, how often the guest's frames ran out (each such request had a gap of silence):
  // a few at loading screens are normal, many mean the endpoint asks for more than is queued or
  // the guest makes its frames slower than they play.
  if (driver->started_) {
    ++driver->callbacks_;
    if (starved) ++driver->starved_callbacks_;
    const uint64_t now = SDL_GetTicks();
    if (!driver->starved_minute_start_ms_) driver->starved_minute_start_ms_ = now;
    if (now - driver->starved_minute_start_ms_ >= 60000) {
      // One or two at a loading screen are normal (seen on Windows: 1 of 6002), so from 10 on.
      if (driver->starved_callbacks_ >= 10) {
        REXAPU_WARN("audio: {} of {} requests from the endpoint found too few frames queued and "
                    "played silence in the last minute ({} samples per request)",
                    driver->starved_callbacks_, driver->callbacks_, driver->device_sample_frames_);
      }
      // The first minute always, as the normal picture; after it only with a gap line. Pieces that come at once, or a long
      // wait and then many, are what a title's mixer has trouble with (callback_pace.h).
      if (!driver->requests_logged_ || driver->starved_callbacks_ >= 10) {
        driver->requests_logged_ = true;
        REXAPU_INFO("audio: the output asked {} times in the last minute, for {} samples at most, {:.1f} ms apart at most, "
                    "{} times within 1 ms of the time before",
                    driver->callbacks_, driver->largest_request_, driver->longest_wait_ns_ / 1e6,
                    driver->requests_at_once_);
      }
      driver->largest_request_ = 0;
      driver->longest_wait_ns_ = 0;
      driver->requests_at_once_ = 0;
      driver->starved_callbacks_ = 0;
      driver->callbacks_ = 0;
      driver->starved_minute_start_ms_ = now;
    }
  }
}

}  // namespace rex::audio::sdl
