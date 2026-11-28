#pragma once
#include <cstdint>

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
}  // namespace rex::graphics::vulkan
