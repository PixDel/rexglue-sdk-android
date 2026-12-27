/**
 * @file        ui/window_sdl.h
 * @brief       SDL3 implementation of the Window abstraction
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's window_win.cc (Ben Vanik, 2020).
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

#include <SDL3/SDL.h>

#include <rex/ui/window.h>
#include <rex/ui/windowed_app_context_sdl.h>

namespace rex::ui {

class WindowSDL final : public Window {
 public:
  WindowSDL(WindowedAppContext& app_context, const std::string_view title,
            uint32_t desired_logical_width, uint32_t desired_logical_height);
  ~WindowSDL() override;

  void* GetNativeWindowHandle() const override;
  bool SetRelativeMouseMode(bool enable) override;
  bool WarpMouseToCenter(int32_t& x_out, int32_t& y_out) override;

  // Called by SDLWindowedAppContext on the UI thread.
  void HandleWindowEvent(SDL_Event& event);
  void HandleKeyEvent(SDL_Event& event);
  void HandleTextInputEvent(SDL_Event& event);
  void HandleMouseEvent(SDL_Event& event);
  void HandleTouchEvent(SDL_Event& event);
  void HandleDropEvent(SDL_Event& event);
  void HandlePaintEvent();

#if REX_PLATFORM_ANDROID
  // Android takes the window's surface away when the app goes to the background (minimized, the
  // device closed) and gives a new one when it comes back; SDL does not tell the presenter. Called
  // from the app's SurfaceView callbacks (Java's thread): before the surface goes, the presenter
  // lets go of it; once the new one exists, it is attached again on the UI thread.
  void AndroidSurfaceDestroyed();
  void AndroidSurfaceCreated();
#endif

 protected:
  uint32_t GetLatestDpiImpl() const override;

  bool OpenImpl() override;
  void RequestCloseImpl() override;

  void ApplyNewFullscreen() override;
  void ApplyNewTitle() override;
  void ApplyNewMouseCapture() override;
  void ApplyNewMouseRelease() override;
  void ApplyNewCursorVisibility(CursorVisibility old_cursor_visibility) override;
  void ApplyNewTextInputActive() override;
  void FocusImpl() override;

  std::unique_ptr<Surface> CreateSurfaceImpl(Surface::TypeFlags allowed_types) override;
  void RequestPaintImpl() override;

 private:
  SDLWindowedAppContext& sdl_app_context() const {
    return static_cast<SDLWindowedAppContext&>(app_context());
  }

  // Performs the common close choreography (OnBeforeClose, native destroy,
  // OnAfterClose). Used by both RequestCloseImpl and the close-requested
  // event handler.
  void PerformClose();
  void DestroySDLWindow();

  void ApplyCursorVisibilityNow();
  void ApplyTextInputActiveNow();
  void RearmCursorAutoHideTimer();

  // Ratio between SDL window coordinates and the physical pixels listeners
  // expect. Never zero.
  float GetPixelDensity() const;

  SDL_Window* sdl_window_ = nullptr;
  SDL_WindowID sdl_window_id_ = 0;
  std::atomic<bool> paint_pending_{false};
#if REX_PLATFORM_ANDROID
  // Held by whoever uses the presenter's surface: the UI thread while it paints or handles a window event, Java's
  // thread while it takes the surface away.
  std::recursive_timed_mutex android_surface_mutex_;
  std::atomic<bool> android_surface_exists_{true};
#endif
  // Auto-hide cursor bookkeeping (CursorVisibility::kAutoHidden).
  SDL_TimerID cursor_hide_timer_ = 0;
};

}  // namespace rex::ui
