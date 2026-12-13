/**
 * @file        input/touch/touch_input_driver.cpp
 * @brief       On-screen touch controls (see touch_input_driver.h).
 */

#include <rex/input/touch/touch_input_driver.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <mutex>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gamepad.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <rex/cvar.h>
#include <rex/input/input.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/window.h>

REXCVAR_DEFINE_STRING(touch_controls, "auto", "Input",
                      "On-screen touch controls: 'auto' (hidden while a game controller is used, back at a touch), "
                      "'on', 'menu' (only the menu and portal buttons) or 'off'")
    .allowed({"auto", "on", "menu", "off"});
REXCVAR_DEFINE_DOUBLE(touch_controls_opacity, 0.45, "Input",
                      "Opacity of the on-screen touch controls (0.1 - 1)")
    .range(0.1, 1.0);
REXCVAR_DEFINE_DOUBLE(touch_controls_scale, 1.0, "Input",
                      "Size of the on-screen touch controls (0.6 - 1.6)")
    .range(0.6, 1.6);
// The chords the two shortcut buttons press; the defaults match skylanders-portal's
// settings_menu_buttons (back+rb) and portal_menu_open_buttons (guide).
REXCVAR_DEFINE_STRING(touch_settings_chord, "back+rb", "Input",
                      "Buttons the touch settings button presses together");
REXCVAR_DEFINE_STRING(touch_portal_chord, "guide", "Input",
                      "Buttons the touch portal button presses together");
REXCVAR_DEFINE_STRING(touch_layout, "", "Input",
                      "Where the on-screen controls sit, as arranged in the settings menu ('a:0.85,0.8;stick:0.15,0.75', "
                      "fractions of the screen), and which are shown ('lt:off;dpad:on'); empty = the defaults");

namespace rex::input::touch {

inline namespace touch_detail {

constexpr DeviceId kTouchDevice = static_cast<DeviceId>(0x544F5543);  // "TOUC"
using Clock = std::chrono::steady_clock;

enum Control : int {
  kA, kB, kX, kY, kLB, kRB, kLT, kRT, kBack, kStart, kSettings, kPortal, kEye,
  // The controls above are the overlay view's first ones (nativeGetState keeps their order for older apps).
  kFirstControls,
  kL3 = kFirstControls, kR3, kDpad,
  kControlCount,
  kStick = kControlCount, kRightStick,
  kPlaceCount,  // everything that has a place on the screen
  kNone = -1,
};

struct ControlInfo {
  const char* label;
  uint16_t button;  // X_INPUT_GAMEPAD_* (0 for triggers and the shortcut buttons)
  ImU32 color;
};

const std::array<ControlInfo, kControlCount> kControls = {{
    {"A", X_INPUT_GAMEPAD_A, IM_COL32(60, 180, 75, 255)},
    {"B", X_INPUT_GAMEPAD_B, IM_COL32(220, 60, 60, 255)},
    {"X", X_INPUT_GAMEPAD_X, IM_COL32(60, 120, 230, 255)},
    {"Y", X_INPUT_GAMEPAD_Y, IM_COL32(235, 190, 40, 255)},
    {"LB", X_INPUT_GAMEPAD_LEFT_SHOULDER, IM_COL32(200, 200, 200, 255)},
    {"RB", X_INPUT_GAMEPAD_RIGHT_SHOULDER, IM_COL32(200, 200, 200, 255)},
    {"LT", 0, IM_COL32(200, 200, 200, 255)},
    {"RT", 0, IM_COL32(200, 200, 200, 255)},
    {"Back", X_INPUT_GAMEPAD_BACK, IM_COL32(200, 200, 200, 255)},
    {"Start", X_INPUT_GAMEPAD_START, IM_COL32(200, 200, 200, 255)},
    {"Menu", 0, IM_COL32(170, 140, 255, 255)},
    {"Portal", 0, IM_COL32(255, 160, 60, 255)},
    {"", 0, IM_COL32(200, 200, 200, 255)},
    {"L3", X_INPUT_GAMEPAD_LEFT_THUMB, IM_COL32(200, 200, 200, 255)},
    {"R3", X_INPUT_GAMEPAD_RIGHT_THUMB, IM_COL32(200, 200, 200, 255)},
    {"", 0, IM_COL32(200, 200, 200, 255)},  // the d-pad: DpadButtons
}};

// What the player can show and hide while arranging (the chips, in this order, kChipColumns in a row). The menu
// button always stays: it leads back here.
constexpr std::array<int, 16> kChips = {kA,  kB,  kX,    kY,     kLB,  kRB,    kLT,         kRT,
                                        kL3, kR3, kDpad, kPortal, kBack, kStart, kStick, kRightStick};
constexpr int kChipColumns = 4;

// Shown unless the player says otherwise: what the games need. The rest can be added.
constexpr bool ShownByDefault(int c) { return c != kL3 && c != kR3 && c != kDpad; }

struct Circle {
  float x = 0, y = 0, r = 0;
  bool Hit(float px, float py, float slack = 1.25f) const {
    const float dx = px - x, dy = py - y;
    return dx * dx + dy * dy <= (r * slack) * (r * slack);
  }
};

constexpr int kMaxPointers = 10;

// The names touch_layout uses, in Control order.
const std::array<const char*, kPlaceCount> kLayoutNames = {"a",    "b",     "x",    "y",      "lb",  "rb",
                                                           "lt",   "rt",    "back", "start",  "menu", "portal",
                                                           "eye",  "l3",    "r3",   "dpad",   "stick", "rstick"};
constexpr float kUnset = -1.0f;

// The player's arrangement: places as fractions of the screen (kUnset: the default) and what is shown.
struct Arrangement {
  std::array<std::array<float, 2>, kPlaceCount> places;
  std::array<bool, kPlaceCount> shown;
  Arrangement() {
    for (int i = 0; i < kPlaceCount; ++i) {
      places[i] = {kUnset, kUnset};
      shown[i] = ShownByDefault(i);
    }
  }
};

Arrangement ParseLayout(const std::string& text) {
  Arrangement p;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find(';', start);
    if (end == std::string::npos) end = text.size();
    const std::string item = text.substr(start, end - start);
    start = end + 1;
    const size_t colon = item.find(':'), comma = item.find(',');
    if (colon == std::string::npos) continue;
    const std::string name = item.substr(0, colon), value = item.substr(colon + 1);
    for (int i = 0; i < kPlaceCount; ++i) {
      if (name != kLayoutNames[i]) continue;
      if (value == "on" || value == "off") {
        p.shown[i] = value == "on" || i == kSettings || i == kEye;
      } else if (comma != std::string::npos && comma > colon) {
        const float x = std::strtof(item.c_str() + colon + 1, nullptr);
        const float y = std::strtof(item.c_str() + comma + 1, nullptr);
        if (x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f) p.places[i] = {x, y};
      }
    }
  }
  return p;
}

std::string FormatLayout(const Arrangement& p) {
  std::string out;
  char buf[64];
  for (int i = 0; i < kPlaceCount; ++i) {
    if (p.places[i][0] != kUnset) {
      std::snprintf(buf, sizeof(buf), "%s%s:%.4f,%.4f", out.empty() ? "" : ";", kLayoutNames[i], p.places[i][0],
                    p.places[i][1]);
      out += buf;
    }
    if (p.shown[i] != ShownByDefault(i)) {
      out += (out.empty() ? "" : ";") + std::string(kLayoutNames[i]) + (p.shown[i] ? ":on" : ":off");
    }
  }
  return out;
}

// A stick: its centre is its place on the screen (State::layout) and stays there; the thumb moves the knob.
struct Stick {
  float x = 0, y = 0;  // the thumb
  bool active = false;
};

// Everything the UI thread (touches, drawing) and the guest thread (GetDeviceState) share.
struct State {
  std::mutex mutex;
  float width = 0, height = 0;  // the picture's size in pixels, from the last draw
  std::array<Circle, kPlaceCount> layout{};  // the sticks' too
  std::array<uint32_t, kMaxPointers> pointer_ids{};
  std::array<int, kMaxPointers> pointer_controls{};
  Stick left, right;
  float dpad_x = 0, dpad_y = 0;  // the thumb on the d-pad
  bool hidden_by_user = false;
  // Arranging the controls (StartLayoutEdit): the places so far, what each finger drags (a Control,
  // -1 none) and how far from the control's centre it took hold.
  bool editing = false;
  Arrangement edit;
  bool edit_choosing = false;  // the chips are open: which controls are shown
  std::array<int, kMaxPointers> edit_drag{};
  std::array<std::array<float, 2>, kMaxPointers> edit_grab{};
  std::function<void(const std::string&)> edit_save;
  bool edit_german = false;  // the hints in German (flag 64)
  Circle done_button, default_button, choose_button;  // pills: half their height is r, their width 5 r
  Circle back_button;                                 // the chips' own
  float chip_x = 0, chip_y = 0, chip_dx = 1, chip_dy = 1, chip_w = 0, chip_h = 0;  // the first's centre, steps, halves
  // touch_layout as last read, and the places it says.
  std::string layout_text;
  Arrangement arrangement;
  // touch_controls = auto with a controller connected: a touch shows the menu and portal buttons
  // until this time (to reach the menu when the controller is gone, e.g. its battery).
  Clock::time_point revealed_until{};
  // Chord buttons pressed by the shortcut buttons, until this time.
  uint16_t pulse_buttons = 0;
  uint8_t pulse_lt = 0, pulse_rt = 0;
  Clock::time_point pulse_until{};

  State() {
    pointer_ids.fill(rex::ui::TouchEvent::kPointerIDNone);
    pointer_controls.fill(kNone);
    edit_drag.fill(-1);
  }
};

State& Shared() {
  static State state;
  return state;
}

// SDL_HasGamepad takes SDL's joystick lock; asked many times a second, so cached for 500 ms.
bool GamepadConnected() {
  static std::atomic<int64_t> next_check_ms{0};
  static std::atomic<bool> connected{false};
  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             Clock::now().time_since_epoch())
                             .count();
  if (now_ms >= next_check_ms.load(std::memory_order_relaxed)) {
    next_check_ms.store(now_ms + 500, std::memory_order_relaxed);
    connected.store(SDL_HasGamepad(), std::memory_order_relaxed);
  }
  return connected.load(std::memory_order_relaxed);
}

// "auto": the last input wins. A touch on the game hands it to the on-screen controls (all of them, the stick
// too), a button or a pushed stick on a controller hands it back. So a device that only claims to be a controller
// (some tablets report one) and never sends anything can't keep the controls hidden once the screen is touched.
std::atomic<bool> g_touch_in_hand{false};

bool SDLCALL WatchPadInput(void*, SDL_Event* event) {
  if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
      (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && std::abs(int(event->gaxis.value)) > 16000)) {
    g_touch_in_hand.store(false, std::memory_order_relaxed);
  }
  return true;
}

// A controller plays: auto mode leaves only the menu and portal buttons.
bool PadInHand() { return GamepadConnected() && !g_touch_in_hand.load(std::memory_order_relaxed); }

// When a menu last said it was shown (NoteMenuShown), in steady-clock milliseconds.
std::atomic<int64_t> g_menu_shown_ms{0};

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch())
      .count();
}

// A menu is open: shown within the last few frames (the game's UI runs at 30 FPS or more).
bool MenuOpen() { return NowMs() - g_menu_shown_ms.load(std::memory_order_relaxed) < 200; }

// Shown for a while after a touch, in auto mode with a controller (State::revealed_until).
bool Revealed(const State& s) { return Clock::now() < s.revealed_until; }

// Whether the controls take touches and are drawn (the eye button aside).
bool ControlsVisible(const State& s) {
  if (s.editing) return true;
  const std::string mode = REXCVAR_GET(touch_controls);
  if (mode == "off" || s.hidden_by_user || MenuOpen()) return false;
  return mode == "on" || mode == "menu" || !PadInHand() || Revealed(s);
}

// Only the menu and portal buttons (touch_controls = menu): the rest is played with a controller.
// (also while a touch revealed them next to a controller: only what reaches the menus).
bool MenuButtonsOnly() {
  const std::string mode = REXCVAR_GET(touch_controls);
  return mode == "menu" || (mode == "auto" && PadInHand());
}

// The arrangement in use: the player's, or the one being made.
const Arrangement& Arranged(const State& s) { return s.editing ? s.edit : s.arrangement; }

// Whether a control (or stick) is offered in the current mode.
bool ControlOffered(const State& s, int control) {
  if (s.editing) return Arranged(s).shown[control];
  if (MenuButtonsOnly()) return control == kSettings || control == kPortal;
  return Arranged(s).shown[control];
}

// The d-pad's buttons under the thumb: eight directions, nothing in the middle.
uint16_t DpadButtons(const State& s) {
  const Circle& c = s.layout[kDpad];
  const float dx = s.dpad_x - c.x, dy = s.dpad_y - c.y;
  const float len = std::sqrt(dx * dx + dy * dy);
  if (c.r <= 0 || len < c.r * 0.22f) return 0;
  uint16_t buttons = 0;
  if (dx > 0.4f * len) buttons |= X_INPUT_GAMEPAD_DPAD_RIGHT;
  if (dx < -0.4f * len) buttons |= X_INPUT_GAMEPAD_DPAD_LEFT;
  if (dy > 0.4f * len) buttons |= X_INPUT_GAMEPAD_DPAD_DOWN;
  if (dy < -0.4f * len) buttons |= X_INPUT_GAMEPAD_DPAD_UP;
  return buttons;
}

// What the game reads for a stick.
void StickAxes(const Stick& stick, const Circle& c, int16_t& out_x, int16_t& out_y) {
  if (!stick.active || c.r <= 0) return;
  const float dx = (stick.x - c.x) / c.r, dy = (stick.y - c.y) / c.r;
  const float len = std::sqrt(dx * dx + dy * dy);
  // The games ignore about the first quarter of a stick (the controller's dead zone), and a thumb on glass
  // rarely reaches the ring's edge: a touch past a small dead zone starts just beyond the game's, and 70 % of
  // the radius is full speed. Before, the first quarter did nothing and full speed was past the ring.
  constexpr float kDead = 0.08f, kFull = 0.7f, kGameDead = 0.27f;
  if (len <= kDead) return;
  const float m = kGameDead + (1.0f - kGameDead) * std::min(1.0f, (len - kDead) / (kFull - kDead));
  out_x = int16_t(std::clamp(dx / len * m * 32767.0f, -32767.0f, 32767.0f));
  out_y = int16_t(std::clamp(-dy / len * m * 32767.0f, -32767.0f, 32767.0f));  // up is positive
}

// Whether a touch at this window pixel lands on an open ImGui window that takes input (a menu):
// then the free stick area leaves it to the menu. The buttons still work there.
bool OverMenuWindow(const State& s, float x, float y) {
  ImGuiContext* g = ImGui::GetCurrentContext();
  if (!g || s.width <= 0 || s.height <= 0) return false;
  const ImVec2 p(x * g->IO.DisplaySize.x / s.width, y * g->IO.DisplaySize.y / s.height);
  for (ImGuiWindow* w : g->Windows) {
    if (!w->WasActive || w->Hidden || (w->Flags & ImGuiWindowFlags_ChildWindow) ||
        (w->Flags & ImGuiWindowFlags_NoMouseInputs)) {
      continue;
    }
    if (w->Rect().Contains(p)) return true;
  }
  return false;
}

// Whether the eye button is there at all.
bool EyeVisible() {
  const std::string mode = REXCVAR_GET(touch_controls);
  if (mode == "off") return false;
  return mode == "on" || mode == "menu" || !PadInHand();
}

void UpdateLayout(State& s, float w, float h) {
  s.width = w;
  s.height = h;
  const float u = std::min(w, h) / 9.0f * float(REXCVAR_GET(touch_controls_scale));
  auto& l = s.layout;
  // Face buttons: a diamond in the bottom right.
  const float cx = w - 2.7f * u, cy = h - 2.6f * u, d = 1.2f * u, r = 0.62f * u;
  l[kA] = {cx, cy + d, r};
  l[kB] = {cx + d, cy, r};
  l[kX] = {cx - d, cy, r};
  l[kY] = {cx, cy - d, r};
  // Shoulders and triggers in the upper corners.
  const float sy = 2.2f * u, sr = 0.55f * u;
  l[kLT] = {1.0f * u, sy, sr};
  l[kLB] = {2.4f * u, sy, sr};
  l[kRB] = {w - 2.4f * u, sy, sr};
  l[kRT] = {w - 1.0f * u, sy, sr};
  // Back, Menu, Portal, Start along the top middle.
  const float ty = 0.8f * u, tr = 0.45f * u;
  l[kBack] = {w * 0.5f - 2.4f * u, ty, tr};
  l[kSettings] = {w * 0.5f - 0.8f * u, ty, tr};
  l[kPortal] = {w * 0.5f + 0.8f * u, ty, tr};
  l[kStart] = {w * 0.5f + 2.4f * u, ty, tr};
  l[kEye] = {0.7f * u, 0.7f * u, 0.38f * u};
  l[kStick] = {2.6f * u, h - 2.6f * u, 1.3f * u};
  l[kRightStick] = {w - 5.6f * u, h - 1.5f * u, 1.0f * u};
  // Not shown unless the player adds them: places as on a controller.
  l[kDpad] = {5.6f * u, h - 1.5f * u, 1.0f * u};
  l[kL3] = {4.9f * u, h - 4.0f * u, 0.5f * u};
  l[kR3] = {w - 5.3f * u, h - 3.9f * u, 0.5f * u};
  // The player's own places (touch_layout, or the ones being arranged), kept on the screen.
  const std::string text = REXCVAR_GET(touch_layout);
  if (text != s.layout_text) {
    s.layout_text = text;
    s.arrangement = ParseLayout(text);
  }
  const auto& places = Arranged(s).places;
  for (int i = 0; i < kPlaceCount; ++i) {
    if (places[i][0] == kUnset) continue;
    l[i].x = std::clamp(places[i][0] * w, l[i].r, std::max(l[i].r, w - l[i].r));
    l[i].y = std::clamp(places[i][1] * h, l[i].r, std::max(l[i].r, h - l[i].r));
  }
  // While arranging: "Done", "Buttons" and "Default" in the middle, and the chips behind "Buttons".
  const float ub = std::min(w, h) / 9.0f;  // whatever the controls' size
  s.done_button = {w * 0.5f - 2.4f * ub, h * 0.42f, 0.42f * ub};
  s.choose_button = {w * 0.5f, h * 0.42f, 0.42f * ub};
  s.default_button = {w * 0.5f + 2.4f * ub, h * 0.42f, 0.42f * ub};
  s.chip_dx = 2.3f * ub;
  s.chip_dy = 1.1f * ub;
  s.chip_w = 1.05f * ub;
  s.chip_h = 0.45f * ub;
  s.chip_x = w * 0.5f - s.chip_dx * (kChipColumns - 1) * 0.5f;
  s.chip_y = h * 0.5f - 1.7f * ub;
  s.back_button = {w * 0.5f, h * 0.5f + 3.0f * ub, 0.42f * ub};
}

// The chip under the finger: its control, kNone for none.
int ChipHit(const State& s, float x, float y) {
  for (size_t i = 0; i < kChips.size(); ++i) {
    const float cx = s.chip_x + s.chip_dx * float(i % kChipColumns), cy = s.chip_y + s.chip_dy * float(i / kChipColumns);
    if (std::fabs(x - cx) <= s.chip_dx * 0.5f && std::fabs(y - cy) <= s.chip_dy * 0.5f) return kChips[i];
  }
  return kNone;
}

bool PillHit(const Circle& c, float x, float y) {
  return std::fabs(x - c.x) <= c.r * 2.6f && std::fabs(y - c.y) <= c.r * 1.3f;
}

void Pulse(State& s, const std::string& chord) {
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  size_t start = 0;
  while (start <= chord.size()) {
    size_t plus = chord.find('+', start);
    std::string name = chord.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
    for (auto& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (name == "a") buttons |= X_INPUT_GAMEPAD_A;
    else if (name == "b") buttons |= X_INPUT_GAMEPAD_B;
    else if (name == "x") buttons |= X_INPUT_GAMEPAD_X;
    else if (name == "y") buttons |= X_INPUT_GAMEPAD_Y;
    else if (name == "lb") buttons |= X_INPUT_GAMEPAD_LEFT_SHOULDER;
    else if (name == "rb") buttons |= X_INPUT_GAMEPAD_RIGHT_SHOULDER;
    else if (name == "back") buttons |= X_INPUT_GAMEPAD_BACK;
    else if (name == "start") buttons |= X_INPUT_GAMEPAD_START;
    else if (name == "guide") buttons |= X_INPUT_GAMEPAD_GUIDE;
    else if (name == "up") buttons |= X_INPUT_GAMEPAD_DPAD_UP;
    else if (name == "down") buttons |= X_INPUT_GAMEPAD_DPAD_DOWN;
    else if (name == "left") buttons |= X_INPUT_GAMEPAD_DPAD_LEFT;
    else if (name == "right") buttons |= X_INPUT_GAMEPAD_DPAD_RIGHT;
    else if (name == "ls") buttons |= X_INPUT_GAMEPAD_LEFT_THUMB;
    else if (name == "rs") buttons |= X_INPUT_GAMEPAD_RIGHT_THUMB;
    else if (name == "lt") lt = 0xFF;
    else if (name == "rt") rt = 0xFF;
    if (plus == std::string::npos) break;
    start = plus + 1;
  }
  s.pulse_buttons = buttons;
  s.pulse_lt = lt;
  s.pulse_rt = rt;
  // Long enough for a game polling at 30 Hz to see the whole chord in one frame.
  s.pulse_until = Clock::now() + std::chrono::milliseconds(200);
}

int FindPointer(const State& s, uint32_t id) {
  for (int i = 0; i < kMaxPointers; ++i) {
    if (s.pointer_ids[i] == id) return i;
  }
  return -1;
}

bool ControlHeld(const State& s, int control) {
  for (int i = 0; i < kMaxPointers; ++i) {
    if (s.pointer_ids[i] != rex::ui::TouchEvent::kPointerIDNone && s.pointer_controls[i] == control) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool TouchControlsSupported() {
  return REX_PLATFORM_ANDROID != 0;
}

void NoteMenuShown() { g_menu_shown_ms.store(NowMs(), std::memory_order_relaxed); }

void PressButtons(const std::string& chord) {
  if (!TouchControlsSupported()) return;
  State& s = Shared();
  std::lock_guard lock(s.mutex);
  Pulse(s, chord);
}

void StartLayoutEdit(std::function<void(const std::string& layout)> save, bool german) {
  if (!TouchControlsSupported()) return;
  State& s = Shared();
  std::lock_guard lock(s.mutex);
  s.edit = ParseLayout(REXCVAR_GET(touch_layout));
  s.edit_choosing = false;
  s.edit_save = std::move(save);
  s.edit_drag.fill(-1);
  s.pointer_ids.fill(rex::ui::TouchEvent::kPointerIDNone);
  s.pointer_controls.fill(kNone);
  s.left.active = s.right.active = false;
  s.hidden_by_user = false;
  s.editing = true;
  s.edit_german = german;
  if (s.width > 0) UpdateLayout(s, s.width, s.height);
  REXLOG_INFO("Touch: arranging the controls");
}

TouchInputDriver::TouchInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order) {}

TouchInputDriver::~TouchInputDriver() {
  DetachFromWindow();
}

X_STATUS TouchInputDriver::Setup() {
  if (!TouchControlsSupported()) return X_STATUS_UNSUCCESSFUL;
  // Once for the process (the game's input system and the portal menu's both set one up).
  static std::once_flag watch;
  std::call_once(watch, [] { SDL_AddEventWatch(WatchPadInput, nullptr); });
  return X_STATUS_SUCCESS;
}

void TouchInputDriver::OnWindowAvailable(rex::ui::Window* window) {
  if (!window) return;
  attached_window_ = window;
  // Ahead of the ImGui drawer: a touch on a control is the controller's, any other one reaches
  // the menus.
  window->AddInputListener(this, window_z_order() + 1000);
  window->AddListener(this);
}

void TouchInputDriver::OnClosing(rex::ui::UIEvent&) {
  DetachFromWindow();
}

void TouchInputDriver::DetachFromWindow() {
  rex::ui::Window* window = attached_window_;
  if (!window) return;
  attached_window_ = nullptr;
  window->RemoveInputListener(this);
  window->RemoveListener(this);
}

void TouchInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  if (!TouchControlsSupported() || REXCVAR_GET(touch_controls) == "off") return;
  DeviceInfo info;
  info.id = kTouchDevice;
  info.name = "Touch controls";
  info.synthetic = true;
  out.push_back(info);
}

X_RESULT TouchInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                                 X_INPUT_CAPABILITIES* out_caps) {
  (void)flags;
  if (id != kTouchDevice) return X_ERROR_DEVICE_NOT_CONNECTED;
  if (out_caps) {
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;
    out_caps->sub_type = 0x01;
    out_caps->gamepad.buttons = 0xFFFF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT TouchInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  if (id != kTouchDevice) return X_ERROR_DEVICE_NOT_CONNECTED;
  State& s = Shared();
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
  {
    std::lock_guard lock(s.mutex);
    for (int c = 0; c < kControlCount && !s.editing; ++c) {
      if (!ControlHeld(s, c)) continue;
      buttons |= kControls[c].button;
      if (c == kLT) lt = 0xFF;
      if (c == kRT) rt = 0xFF;
      if (c == kDpad) buttons |= DpadButtons(s);
    }
    if (Clock::now() < s.pulse_until) {
      buttons |= s.pulse_buttons;
      lt = std::max(lt, s.pulse_lt);
      rt = std::max(rt, s.pulse_rt);
    }
    if (!s.editing) {
      StickAxes(s.left, s.layout[kStick], lx, ly);
      StickAxes(s.right, s.layout[kRightStick], rx, ry);
    }
  }
  if (buttons != last_logged_buttons_) {
    REXLOG_DEBUG("Touch: buttons {:04X}", buttons);
    last_logged_buttons_ = buttons;
  }
  // Like a real pad, the packet number moves only when the state changes.
  const uint64_t signature = uint64_t(buttons) | (uint64_t(lt) << 16) | (uint64_t(rt) << 24) |
                             (uint64_t(uint16_t(lx)) << 32) | (uint64_t(uint16_t(ly)) << 48);
  const uint32_t right_signature = uint32_t(uint16_t(rx)) | (uint32_t(uint16_t(ry)) << 16);
  if (signature != last_signature_ || right_signature != last_right_signature_) {
    last_signature_ = signature;
    last_right_signature_ = right_signature;
    ++packet_number_;
  }
  if (out_state) {
    std::memset(out_state, 0, sizeof(*out_state));
    out_state->packet_number = packet_number_;
    out_state->gamepad.buttons = buttons;
    out_state->gamepad.left_trigger = lt;
    out_state->gamepad.right_trigger = rt;
    out_state->gamepad.thumb_lx = lx;
    out_state->gamepad.thumb_ly = ly;
    out_state->gamepad.thumb_rx = rx;
    out_state->gamepad.thumb_ry = ry;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT TouchInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  (void)vibration;
  return id == kTouchDevice ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT TouchInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                              X_INPUT_KEYSTROKE* out_keystroke) {
  (void)flags;
  (void)out_keystroke;
  return id == kTouchDevice ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

void TouchInputDriver::OnTouchEvent(rex::ui::TouchEvent& e) {
  State& s = Shared();
  std::lock_guard lock(s.mutex);
  if (s.width <= 0) return;  // not drawn yet
  // Touches and the layout are both in the window's physical pixels (the layout comes from the
  // Android overlay view's size, see nativeSetViewSize).
  const float x = e.x(), y = e.y();
  const uint32_t id = e.pointer_id();
  using Action = rex::ui::TouchEvent::Action;

  if (s.editing) {
    e.set_handled(true);  // the game and the menus get nothing meanwhile
    if (e.action() == Action::kDown) {
      if (s.edit_choosing) {  // the chips: a tap shows or hides a control
        const int chip = ChipHit(s, x, y);
        if (chip != kNone) {
          s.edit.shown[chip] = !s.edit.shown[chip];
        } else if (PillHit(s.back_button, x, y)) {
          s.edit_choosing = false;
        }
        return;
      }
      if (PillHit(s.choose_button, x, y)) {
        s.edit_choosing = true;
        return;
      }
      if (PillHit(s.done_button, x, y)) {
        s.editing = false;
        const std::string layout = FormatLayout(s.edit);
        rex::cvar::SetFlagByName("touch_layout", layout);
        REXLOG_INFO("Touch: controls arranged: '{}'", layout);
        if (s.edit_save) s.edit_save(layout);
        s.edit_save = nullptr;
        s.edit_drag.fill(-1);
        s.pointer_ids.fill(rex::ui::TouchEvent::kPointerIDNone);
        s.pointer_controls.fill(kNone);
        return;
      }
      if (PillHit(s.default_button, x, y)) {
        s.edit = Arrangement();
        UpdateLayout(s, s.width, s.height);
        return;
      }
      // The control under the finger (the nearest, for overlapping ones).
      int hit = -1;
      float best = 0;
      for (int i = 0; i < kPlaceCount; ++i) {
        if (i == kEye || !ControlOffered(s, i)) continue;
        const Circle& c = s.layout[i];
        const float r = i >= kDpad ? c.r : c.r * 1.25f;
        const float d = (x - c.x) * (x - c.x) + (y - c.y) * (y - c.y);
        if (d <= r * r && (hit < 0 || d < best)) {
          hit = i;
          best = d;
        }
      }
      const int slot = FindPointer(s, rex::ui::TouchEvent::kPointerIDNone);
      if (hit < 0 || slot < 0) return;
      s.pointer_ids[slot] = id;
      s.pointer_controls[slot] = kNone;
      s.edit_drag[slot] = hit;
      s.edit_grab[slot] = {x - s.layout[hit].x, y - s.layout[hit].y};
      return;
    }
    const int slot = FindPointer(s, id);
    if (slot < 0) return;
    if (e.action() == Action::kMove && s.edit_drag[slot] >= 0) {
      const int i = s.edit_drag[slot];
      s.edit.places[i] = {std::clamp((x - s.edit_grab[slot][0]) / s.width, 0.0f, 1.0f),
                           std::clamp((y - s.edit_grab[slot][1]) / s.height, 0.0f, 1.0f)};
      UpdateLayout(s, s.width, s.height);
    } else if (e.action() != Action::kMove) {
      s.pointer_ids[slot] = rex::ui::TouchEvent::kPointerIDNone;
      s.edit_drag[slot] = -1;
    }
    return;
  }

  if (e.action() == Action::kDown) {
    REXLOG_DEBUG("Touch: down at {:.0f},{:.0f} (picture {:.0f}x{:.0f})", x, y, s.width, s.height);
    if (EyeVisible() && s.layout[kEye].Hit(x, y, 1.5f)) {
      s.hidden_by_user = !s.hidden_by_user;
      e.set_handled(true);
      return;
    }
    // A controller is connected and the controls are hidden for it: a touch on the game brings them all back, and
    // this touch already counts (a thumb on the stick moves it at once). The controller's next input hides them.
    if (REXCVAR_GET(touch_controls) == "auto" && GamepadConnected() && !MenuOpen()) {
      g_touch_in_hand.store(true, std::memory_order_relaxed);
    }
    if (!ControlsVisible(s)) return;
    int control = kNone;
    for (int c = 0; c < kControlCount; ++c) {
      if (c != kEye && ControlOffered(s, c) && s.layout[c].Hit(x, y)) {
        control = c;
        break;
      }
    }
    // The sticks sit where they are (the player's arrangement); a thumb that lands a little beside the ring counts.
    for (const int c : {int(kStick), int(kRightStick)}) {
      Stick& stick = c == kStick ? s.left : s.right;
      if (control != kNone || stick.active || !ControlOffered(s, c) || !s.layout[c].Hit(x, y, 1.45f) ||
          OverMenuWindow(s, x, y)) {
        continue;
      }
      control = c;
      stick = {x, y, true};
    }
    if (control == kDpad) {
      s.dpad_x = x;
      s.dpad_y = y;
    }
    if (control == kNone) return;  // for the menus (ImGui)
    if (control == kSettings) Pulse(s, REXCVAR_GET(touch_settings_chord));
    if (control == kPortal) Pulse(s, REXCVAR_GET(touch_portal_chord));
    const int slot = FindPointer(s, rex::ui::TouchEvent::kPointerIDNone);
    if (slot >= 0) {
      s.pointer_ids[slot] = id;
      s.pointer_controls[slot] = control;
    }
    e.set_handled(true);
    return;
  }

  const int slot = FindPointer(s, id);
  if (slot < 0) return;
  const int control = s.pointer_controls[slot];
  if (e.action() == Action::kMove) {
    // The centre stays where it is, however far the thumb goes: past the ring is full speed that way (StickAxes),
    // and the knob stops at the ring's edge.
    if (control == kStick || control == kRightStick) {
      Stick& stick = control == kStick ? s.left : s.right;
      stick.x = x;
      stick.y = y;
    } else if (control == kDpad) {
      s.dpad_x = x;
      s.dpad_y = y;
    }
  } else {  // up or cancel
    if (control == kStick) s.left.active = false;
    if (control == kRightStick) s.right.active = false;
    s.pointer_ids[slot] = rex::ui::TouchEvent::kPointerIDNone;
    s.pointer_controls[slot] = kNone;
  }
  e.set_handled(true);
}

TouchControlsDialog::TouchControlsDialog(rex::ui::ImGuiDrawer* imgui_drawer)
    : ImGuiDialog(imgui_drawer) {}

TouchControlsDialog::~TouchControlsDialog() = default;

void TouchControlsDialog::OnDraw(ImGuiIO& io) {
  if (!TouchControlsSupported()) return;
  State& s = Shared();
  std::lock_guard lock(s.mutex);
  UpdateLayout(s, io.DisplaySize.x, io.DisplaySize.y);
  if (!EyeVisible()) return;

  ImDrawList* dl = ImGui::GetForegroundDrawList();
  ImFont* font = ImGui::GetFont();
  const float opacity = float(REXCVAR_GET(touch_controls_opacity));
  auto alpha = [&](ImU32 c, float a) {
    return (c & 0x00FFFFFF) | (ImU32(std::clamp(a * opacity, 0.0f, 1.0f) * 255.0f) << 24);
  };
  auto centered_text = [&](const Circle& c, const char* text, float size, ImU32 col) {
    const ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    dl->AddText(font, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), col, text);
  };

  // The eye: shows / hides the controls.
  {
    const Circle& c = s.layout[kEye];
    const ImU32 col = alpha(IM_COL32(255, 255, 255, 255), s.hidden_by_user ? 0.8f : 1.0f);
    dl->AddCircle(ImVec2(c.x, c.y), c.r, col, 32, 2.5f);
    // An eye shape: two arcs and a pupil; struck through while the controls are hidden.
    dl->PathArcTo(ImVec2(c.x, c.y + c.r * 0.9f), c.r * 1.05f, -2.25f, -0.89f, 16);
    dl->PathStroke(col, 0, 2.0f);
    dl->PathArcTo(ImVec2(c.x, c.y - c.r * 0.9f), c.r * 1.05f, 0.89f, 2.25f, 16);
    dl->PathStroke(col, 0, 2.0f);
    dl->AddCircleFilled(ImVec2(c.x, c.y), c.r * 0.22f, col, 16);
    if (s.hidden_by_user) {
      dl->AddLine(ImVec2(c.x - c.r * 0.7f, c.y - c.r * 0.7f), ImVec2(c.x + c.r * 0.7f, c.y + c.r * 0.7f),
                  col, 2.5f);
    }
  }
  if (!ControlsVisible(s)) return;

  for (int ci = 0; ci < kControlCount; ++ci) {
    if (ci == kEye || !ControlOffered(s, ci)) continue;
    const Circle& c = s.layout[ci];
    const bool held = ControlHeld(s, ci);
    const ControlInfo& info = kControls[ci];
    const bool face = ci <= kY;
    const ImU32 fill = alpha(face ? info.color : IM_COL32(40, 40, 40, 255), held ? 0.95f : 0.55f);
    const ImU32 edge = alpha(IM_COL32(255, 255, 255, 255), held ? 1.0f : 0.7f);
    if (ci == kLB || ci == kRB || ci == kLT || ci == kRT) {
      const ImVec2 a(c.x - c.r * 1.2f, c.y - c.r * 0.75f), b(c.x + c.r * 1.2f, c.y + c.r * 0.75f);
      dl->AddRectFilled(a, b, fill, c.r * 0.4f);
      dl->AddRect(a, b, edge, c.r * 0.4f, 0, 2.0f);
    } else {
      dl->AddCircleFilled(ImVec2(c.x, c.y), c.r, fill, 40);
      dl->AddCircle(ImVec2(c.x, c.y), c.r, edge, 40, 2.0f);
    }
    const float text_size = face ? c.r * 1.1f : c.r * (std::strlen(info.label) > 2 ? 0.62f : 0.85f);
    centered_text(c, info.label, text_size,
                  alpha(face ? IM_COL32(255, 255, 255, 255) : info.color, 1.0f));
  }

  // The sticks: a ring at the stick's place and the knob under the thumb.
  for (const int ci : {int(kStick), int(kRightStick)}) {
    if (!ControlOffered(s, ci)) continue;
    const Stick& stick = ci == kStick ? s.left : s.right;
    const Circle& c = s.layout[ci];
    float dx = stick.active ? stick.x - c.x : 0, dy = stick.active ? stick.y - c.y : 0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len > c.r) {
      dx *= c.r / len;
      dy *= c.r / len;
    }
    dl->AddCircleFilled(ImVec2(c.x, c.y), c.r, alpha(IM_COL32(40, 40, 40, 255), stick.active ? 0.5f : 0.3f), 48);
    dl->AddCircle(ImVec2(c.x, c.y), c.r, alpha(IM_COL32(255, 255, 255, 255), 0.6f), 48, 2.0f);
    dl->AddCircleFilled(ImVec2(c.x + dx, c.y + dy), c.r * 0.45f,
                        alpha(IM_COL32(220, 220, 220, 255), stick.active ? 0.9f : 0.5f), 32);
  }
}

}  // namespace rex::input::touch

#if REX_PLATFORM_ANDROID
#include <jni.h>

// The on-screen controls are drawn by an Android View over the game (TouchOverlayView), not with
// ImGui: an ImGui drawer forces the presenter to paint every guest frame from the UI thread,
// which halved the frame rate. The View tells its size here and polls the state to draw.
extern "C" JNIEXPORT void JNICALL Java_de_pixdel_ssarecomp_TouchOverlayView_nativeSetViewSize(
    JNIEnv*, jclass, jint width, jint height) {
  using namespace rex::input::touch;
  State& s = Shared();
  std::lock_guard lock(s.mutex);
  UpdateLayout(s, float(width), float(height));
}

// out: [0] flags (1 eye visible, 2 controls visible, 4 hidden by user, 8 stick active, 16 menu buttons only,
// 32 arranging, 64 in German), [1] held control bits (Control), [2] opacity, [3..6] stick base x, y, knob x, y,
// [7] stick radius, then x, y, r for each of the first controls (kFirstControls of them), then the stick's resting
// x, y, and while arranging the "Done" and "Default" pills' x, y, r. An app from before the right stick reads up to
// here. Then: the shown controls' bits (Control, the sticks too), the d-pad's directions held (1 up, 2 down,
// 4 left, 8 right), the chips open (1), x, y, r of L3, R3, the d-pad and the right stick, the right stick's
// knob x, y and whether it is held, the "Buttons" pill's and the chips' pill's x, y, r, and the chips' first centre
// x, y, steps x, y and half width and height.
extern "C" JNIEXPORT jint JNICALL Java_de_pixdel_ssarecomp_TouchOverlayView_nativeGetState(
    JNIEnv* env, jclass, jfloatArray out) {
  using namespace rex::input;
  using namespace rex::input::touch;
  State& s = Shared();
  std::array<float, 8 + 3 * kFirstControls + 8 + 30> buf{};
  size_t n = 0;
  {
    std::lock_guard lock(s.mutex);
    // Again each poll: touch_controls_scale changes in the settings menu apply at once.
    if (s.width > 0) UpdateLayout(s, s.width, s.height);
    auto put = [&](std::initializer_list<float> values) {
      for (const float v : values) buf[n++] = v;
    };
    auto put_circle = [&](const Circle& c) { put({c.x, c.y, c.r}); };
    uint32_t flags = 0;
    if (s.width > 0 && (EyeVisible() || Revealed(s))) flags |= 1;
    if (s.width > 0 && ControlsVisible(s)) flags |= 2;
    if (s.hidden_by_user) flags |= 4;
    if (s.left.active) flags |= 8;
    if (MenuButtonsOnly() && !s.editing) flags |= 16;
    if (s.editing) flags |= 32 | 1 | 2 | (s.edit_german ? 64 : 0);
    uint32_t held = 0, shown = 0;
    for (int c = 0; c < kPlaceCount; ++c) {
      if (c < kControlCount && ControlHeld(s, c)) held |= 1u << c;
      if (c == kEye || ControlOffered(s, c)) shown |= 1u << c;
    }
    const auto& l = s.layout;
    // A hidden one is off the screen for an app that doesn't know the shown bits.
    auto place = [&](int c) { return (shown >> c) & 1 ? l[c] : Circle{-10000.0f, -10000.0f, l[c].r}; };
    const Circle left = place(kStick);
    put({float(flags), float(held), float(REXCVAR_GET(touch_controls_opacity)), left.x, left.y,
         s.left.active ? s.left.x : left.x, s.left.active ? s.left.y : left.y, left.r});
    for (int c = 0; c < kFirstControls; ++c) put_circle(place(c));
    put({left.x, left.y});
    put_circle(s.done_button);
    put_circle(s.default_button);

    const uint16_t dpad = ControlHeld(s, kDpad) ? DpadButtons(s) : 0;
    put({float(shown),
         float((dpad & X_INPUT_GAMEPAD_DPAD_UP ? 1 : 0) | (dpad & X_INPUT_GAMEPAD_DPAD_DOWN ? 2 : 0) |
               (dpad & X_INPUT_GAMEPAD_DPAD_LEFT ? 4 : 0) | (dpad & X_INPUT_GAMEPAD_DPAD_RIGHT ? 8 : 0)),
         s.editing && s.edit_choosing ? 1.0f : 0.0f});
    for (const int c : {int(kL3), int(kR3), int(kDpad), int(kRightStick)}) put_circle(l[c]);
    const Circle& right = l[kRightStick];
    put({s.right.active ? s.right.x : right.x, s.right.active ? s.right.y : right.y, s.right.active ? 1.0f : 0.0f});
    put_circle(s.choose_button);
    put_circle(s.back_button);
    put({s.chip_x, s.chip_y, s.chip_dx, s.chip_dy, s.chip_w, s.chip_h});
  }
  env->SetFloatArrayRegion(out, 0, std::min<jsize>(env->GetArrayLength(out), jsize(n)), buf.data());
  return jint(kFirstControls);
}
// Android's Back (gesture or key, SSAActivity.onBackPressed): closes an open menu (B), otherwise
// opens the settings menu, so the game can always be closed without a controller.
extern "C" JNIEXPORT void JNICALL Java_de_pixdel_ssarecomp_SSAActivity_nativeBackPressed(JNIEnv*,
                                                                                       jclass) {
  using namespace rex::input::touch;
  State& s = Shared();
  std::lock_guard lock(s.mutex);
  if (s.editing) {  // leaves arranging, the places as they were
    s.editing = false;
    s.edit_save = nullptr;
    s.edit_drag.fill(-1);
    s.pointer_ids.fill(rex::ui::TouchEvent::kPointerIDNone);
    s.pointer_controls.fill(kNone);
    if (s.width > 0) UpdateLayout(s, s.width, s.height);
    return;
  }
  Pulse(s, MenuOpen() ? std::string("b") : REXCVAR_GET(touch_settings_chord));
}
#endif
