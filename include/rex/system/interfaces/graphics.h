/**
 * @file        system/interfaces/graphics.h
 * @brief       Abstract graphics system interface for dependency injection
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <filesystem>

#include <rex/system/xtypes.h>

// Forward declarations
namespace rex::runtime {
class FunctionDispatcher;
}
namespace rex::ui {
class GraphicsProvider;
class Presenter;
class WindowedAppContext;
}  // namespace rex::ui
namespace rex::system {
class KernelState;
}

namespace rex::system {

// A draw packet the command processor executed, for tools that compare the guest's GPU state with
// their own view of it (for example NativeXRenderer's observer). Plain data, so it crosses the GPU
// plugin boundary; the pointers are valid only during the callback.
struct GpuDrawInfo {
  uint32_t packet_address;  // physical address of the draw packet's type-3 header
  uint32_t opcode;          // PM4_DRAW_INDX or PM4_DRAW_INDX_2
  const uint32_t* registers;  // the register file after the packet (VGT_DRAW_INITIATOR included)
  uint32_t register_count;
  uint64_t bin_mask;    // predicated tiling: the packet ran because bin_mask & bin_select != 0
  uint64_t bin_select;
  bool issued;          // false if the draw was dropped (viz query kill, backend failure)
  // The bound shaders (hash 0 if none). The constant maps are
  // rex::graphics::Shader::ConstantRegisterMap, null until the backend analyzed the shader.
  uint64_t vertex_shader_hash;
  uint64_t pixel_shader_hash;
  const void* vertex_shader_constants;
  const void* pixel_shader_constants;
  uint8_t vertex_shader_memexport;  // eM# written by memexport (0 = none)
  uint8_t pixel_shader_memexport;
};
using GpuDrawObserver = void (*)(void* user, const GpuDrawInfo& info);

// A renderer that draws on the GPU thread from the command processor's own state (host rendering off): every draw
// packet the command processor executes, with its register file as it stands (writable during the call, for
// temporary overrides the callee restores), and every swap. Predication, command buffers the guest runs and
// packets the guest writes itself are all in that state. The pointers are valid only during the call.
struct NativeDrawInfo {
  uint32_t* registers;
  uint32_t register_count;
  uint32_t packet_address;  // physical address of the draw packet's type-3 header
  bool copy;                // RB_MODECONTROL is a copy (a resolve): no draw, the copy registers are set
  const uint32_t* vertex_ucode;  // host endian, as the SDK's shaders keep it (null if none)
  uint32_t vertex_ucode_dwords;
  uint64_t vertex_hash;
  const uint32_t* pixel_ucode;
  uint32_t pixel_ucode_dwords;
  uint64_t pixel_hash;
};
struct NativeRenderer {
  void* user = nullptr;
  void (*draw)(void* user, const NativeDrawInfo& info) = nullptr;
  void (*swap)(void* user, uint32_t frontbuffer, uint32_t width, uint32_t height) = nullptr;
};

// Answers a guest occlusion query that ended (see IGraphicsSystem::SetOcclusionQueryResolver):
// sample_count_address is the physical address of the query's sample counts. Returns true with the
// number of samples that passed, at the guest's resolution, or false for the fake sample count.
using OcclusionQueryResolver = bool (*)(void* user, uint32_t sample_count_address, uint64_t* samples);

// Passed by the command processor before it signals the guest (see IGraphicsSystem::SetSignalGate).
using GpuSignalGate = void (*)(void* user);

// Called by the command processor after it executed one of the guest's swaps, with the number executed so far
// (see IGraphicsSystem::SetSwapObserver).
using GpuSwapObserver = void (*)(void* user, uint64_t swaps_executed);

// The guest's display gamma ramp, as the GPU's display controller holds it (the DC_LUT registers) and the
// command processor tracks it (see IGraphicsSystem::GetGammaRamp).
struct GammaRamp {
  // The 256-entry table (DC_LUT_30_COLOR): 10 bits per channel, blue in bits 0:9, green in 10:19, red in
  // 20:29. Used for 8-bit front buffers.
  uint32_t table[256];
  // The piecewise linear ramp (DC_LUT_PWL_DATA), 128 entries of red, green and blue: base in bits 0:15,
  // delta in bits 16:31. Used for 10-bit front buffers.
  uint32_t pwl[128][3];
  // Changes whenever the guest writes either of them.
  uint64_t version;
};

class IGraphicsSystem {
 public:
  virtual ~IGraphicsSystem() = default;

  // Build the provider + presenter. Safe to call standalone (without a
  // Runtime) to stand up a window + ImGui for an installer. Idempotent.
  // Must be called before SetupGuestGpu if presentation is desired: some
  // backends (e.g. Vulkan) bake swapchain support into the provider, and
  // a headless provider from SetupGuestGpu cannot be upgraded in place.
  virtual X_STATUS SetupPresentation(ui::WindowedAppContext* app_context) = 0;

  // Wire the GPU into the guest address space: MMIO, command processor,
  // vsync worker. Needs the Runtime's dispatcher + kernel state. If
  // SetupPresentation has not been called, a headless provider is built.
  virtual X_STATUS SetupGuestGpu(runtime::FunctionDispatcher* function_dispatcher,
                                 KernelState* kernel_state) = 0;

  virtual bool has_presentation() const = 0;

  // --- Optional capabilities, default no-op -------------------------------

  // Host presentation objects for ReXApp's overlay wiring; custom systems may
  // leave these null.
  virtual ui::GraphicsProvider* provider() const { return nullptr; }
  virtual ui::Presenter* presenter() const { return nullptr; }

  // Count of presented guest frames (guest swaps) only -- see
  // CommandProcessor::guest_frame_count() for what does and doesn't advance
  // it. Used for the debug overlay's guest FPS/frametime readout.
  virtual uint64_t guest_frame_count() const { return 0; }

  // Copies what the GPU's resolves wrote to this guest physical range back into
  // guest memory and returns once it is there, for game code that reads a
  // render-to-texture result on the CPU at a known point (a hook on that code
  // calls this first). False if nothing there was resolved lately or the
  // backend can't read back.
  virtual bool ReadBackResolvedMemory(uint32_t physical_address, uint32_t length) {
    (void)physical_address;
    (void)length;
    return false;
  }

  // Guest GPU services reached from the xboxkrnl Vd* exports.
  virtual void SetInterruptCallback(uint32_t callback, uint32_t user_data) {
    (void)callback;
    (void)user_data;
  }
  virtual void InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
    (void)ptr;
    (void)size_log2;
  }
  virtual void EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2) {
    (void)ptr;
    (void)block_size_log2;
  }

  // Called on the GPU thread for every draw packet the command processor executes; nullptr turns it
  // off. Off by default, and free when off. Returns false if the system has no command processor.
  virtual bool SetDrawObserver(GpuDrawObserver observer, void* user) {
    (void)observer;
    (void)user;
    return false;
  }

  // Host rendering on or off. Off, the command processor still executes every packet (registers,
  // fences, interrupts, swaps, event writes) but draws nothing on the host: draws, clears and resolves
  // are skipped, and occlusion queries report the fake sample count, or what the occlusion query
  // resolver answers. For a renderer that draws the guest's frames itself from another source
  // (NativeXRenderer). On by default; may be changed at any time. Returns false if the system has no
  // command processor.
  virtual bool SetHostRendering(bool enabled) {
    (void)enabled;
    return false;
  }

  // The renderer called for every draw and swap while host rendering is off (NativeRenderer); nullptr turns it
  // off. Returns false if the system has no command processor.
  virtual bool SetNativeRenderer(const NativeRenderer* renderer) {
    (void)renderer;
    return false;
  }

  // Called on the GPU thread when a guest occlusion query ends and the command processor has no host
  // query for it (host rendering off, or host queries disabled), to answer it in place of the fake
  // sample count. For a renderer that draws the guest's frames itself and measures the queries.
  // nullptr turns it off. Returns false if the system has no command processor.
  virtual bool SetOcclusionQueryResolver(OcclusionQueryResolver resolver, void* user) {
    (void)resolver;
    (void)user;
    return false;
  }

  // Called on the GPU thread before the command processor does anything the guest can see as the GPU's
  // progress: a write to guest memory (EVENT_WRITE_SHD fences, MEM_WRITE, COND_WRITE, REG_TO_MEM,
  // EVENT_WRITE_EXT and _ZPD, scratch register and read pointer write-backs) or an interrupt (INTERRUPT,
  // XE_SWAP). A renderer that draws the guest's frames on a thread of its own, from guest memory, waits
  // there until it has consumed what the guest submitted so far: the guest then never sees the GPU further
  // along than that renderer, and does not reuse memory it still reads. nullptr turns it off. Returns false
  // if the system has no command processor.
  virtual bool SetSignalGate(GpuSignalGate gate, void* user) {
    (void)gate;
    (void)user;
    return false;
  }

  // The guest's swaps: VdSwap writes one into the ring buffer for every frame the guest presents, and the
  // command processor executes it in its turn, after what the guest submitted before it and at the pace the
  // guest's frames are shown (the guest's own waits for the vertical blank come first in the ring buffer). A
  // renderer that presents the guest's frames itself, when the guest calls its present function, can show
  // each one when its swap executes instead, as the host presenters do: the guest's CPU runs ahead of the
  // command processor, and its delays then do not reach the screen.
  // NoteSwapIssued: called by VdSwap after it wrote a swap into the ring buffer.
  virtual void NoteSwapIssued() {}
  // The swaps issued (VdSwap calls) and executed so far. Safe from any thread. Returns false if the system has
  // no command processor.
  virtual bool GetSwapCounts(uint64_t& issued, uint64_t& executed) {
    issued = executed = 0;
    return false;
  }
  // Called on the GPU thread after every swap the command processor executes. nullptr turns it off. Returns
  // false if the system has no command processor.
  virtual bool SetSwapObserver(GpuSwapObserver observer, void* user) {
    (void)observer;
    (void)user;
    return false;
  }

  // The guest's current display gamma ramp, for a renderer that presents the guest's frames itself. The
  // host presenters apply it to the front buffer; such a renderer has to as well. Safe from any thread.
  // Returns false if the system has no command processor.
  virtual bool GetGammaRamp(GammaRamp& ramp) {
    (void)ramp;
    return false;
  }

  // Persistent shader/pipeline storage under the cache root. Default: none.
  virtual void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                                       bool blocking) {
    (void)cache_root;
    (void)title_id;
    (void)blocking;
  }

  // One-shot convenience for callers that don't care about the split.
  X_STATUS Setup(runtime::FunctionDispatcher* function_dispatcher, KernelState* kernel_state,
                 ui::WindowedAppContext* app_context, bool with_presentation) {
    if (with_presentation && !has_presentation()) {
      X_STATUS status = SetupPresentation(app_context);
      if (XFAILED(status)) {
        return status;
      }
    }
    return SetupGuestGpu(function_dispatcher, kernel_state);
  }

  virtual void Shutdown() = 0;

  // Flush persistent shader/pipeline caches before process exit.
  virtual void FlushShaderStorage() {}
};

}  // namespace rex::system
