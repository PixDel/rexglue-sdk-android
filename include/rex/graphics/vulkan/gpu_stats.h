#pragma once
#include <cstdint>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex::graphics::vulkan {
// Per-second GPU work counters for vulkan_submission_stats (GPU thread only).
struct GpuWorkStats {
  uint64_t render_passes = 0;
  uint64_t transfer_calls = 0;      // PerformTransfersAndResolveClears
  uint64_t transfers = 0;           // ownership transfers performed
  uint64_t transfer_tiles = 0;      // EDRAM tiles copied by them
  uint64_t resolve_clears = 0;
  uint64_t copies = 0;              // IssueCopy (resolves)
  uint64_t draws = 0;
  uint64_t draws_at_log = 0;
};
inline uint64_t g_gpu_frame = 0;  // swaps so far (not reset)
inline GpuWorkStats g_gpu_work_stats;

// GPU time per render pass (vulkan_pass_profile_frame): while `recording`, the deferred command
// buffer writes a timestamp right before each render pass begins and right after it ends. The
// command processor reads them back at the end of each profiled frame.
// What a compute dispatch does, for the profile (set right before the dispatch is recorded).
enum GpuDispatchKind : uint32_t {
  kGpuDispatchTextureLoad,
  kGpuDispatchResolveCopy,
  kGpuDispatchResolveClear,
  kGpuDispatchDepthStore,
  kGpuDispatchEdramDump,
  kGpuDispatchDownscale,
  kGpuDispatchSwap,
  kGpuDispatchOther,
  kGpuDispatchKindCount,
};
inline const char* const kGpuDispatchKindNames[kGpuDispatchKindCount] = {
    "texture load", "resolve copy", "resolve clear", "depth store",
    "EDRAM dump",   "downscale",    "swap",          "other compute"};

struct GpuPassMark {
  uint32_t slot;
  const char* tag;       // what issued the pass ("draw", "transfer")
  uint32_t width, height;
  uint8_t colors, depth;  // attachments (colors 0xFF: a render pass object)
  uint8_t begin;  // 1: before a pass, 0: after it, 2: frame end, 3: submission end, 4: start
  uint64_t draws;         // g_gpu_work_stats.draws when written
  uint64_t copies;        // g_gpu_work_stats.copies when written
  uint32_t dispatches, transfers, barriers;  // recorded commands so far (GpuPassProfile)
  uint32_t dispatch_kinds[kGpuDispatchKindCount];
};
struct GpuPassProfile {
  bool recording = false;
  VkQueryPool pool = VK_NULL_HANDLE;
  uint32_t capacity = 0;
  std::vector<GpuPassMark> marks;
  const char* tag = "draw";
  // Commands recorded while recording: compute dispatches, copies and clears, pipeline barriers.
  uint32_t dispatches = 0, transfers = 0, barriers = 0;
  uint32_t dispatch_kinds[kGpuDispatchKindCount] = {};
  uint32_t dispatch_kind = kGpuDispatchOther;  // of the next dispatch
};
inline GpuPassProfile g_pass_profile;
inline void ProfileDispatchKind(GpuDispatchKind kind) { g_pass_profile.dispatch_kind = kind; }
}  // namespace rex::graphics::vulkan
