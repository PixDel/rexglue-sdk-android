#pragma once
/**
 * @file        rex/input/touch/touch_input_driver.h
 * @brief       On-screen touch controls: a virtual controller for touch screens (Android).
 *
 * A stick that appears where the left thumb lands, A/B/X/Y, the shoulder buttons and triggers,
 * Back/Start, and two shortcut buttons that press a controller chord (settings menu, portal
 * menu). The controller counts as synthetic, so it plays as player 1 next to a real pad; real
 * pads take players 1-4 in connection order.
 *
 * touch_controls: "auto" shows them while no game controller is connected, "on" always, "off"
 * never. The eye button in the top left corner hides them (and shows them again).
 */

#include <chrono>
#include <string>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include <rex/input/input_driver.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/window_listener.h>

namespace rex::input::touch {

class TouchInputDriver final : public InputDriver,
                               public rex::ui::WindowInputListener,
                               public rex::ui::WindowListener {
 public:
  explicit TouchInputDriver(rex::ui::Window* window, size_t window_z_order);
  ~TouchInputDriver() override;

  X_STATUS Setup() override;
  void EnumerateDevices(std::vector<DeviceInfo>& out) override;
  X_RESULT GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) override;
  X_RESULT GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                 X_INPUT_CAPABILITIES* out_caps) override;
  X_RESULT SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) override;
  X_RESULT GetDeviceKeystroke(DeviceId id, uint32_t flags,
                              X_INPUT_KEYSTROKE* out_keystroke) override;

  void OnWindowAvailable(rex::ui::Window* window) override;

  // WindowInputListener
  void OnTouchEvent(rex::ui::TouchEvent& e) override;
  // WindowListener
  void OnClosing(rex::ui::UIEvent& e) override;

 private:
  void DetachFromWindow();
  rex::ui::Window* attached_window_ = nullptr;
  uint32_t packet_number_ = 0;
  uint16_t last_logged_buttons_ = 0;
  uint64_t last_signature_ = 0;
  uint32_t last_right_signature_ = 0;  // the right stick's
};

// Draws the touch controls over the picture (an ImGui dialog that stays open for the whole run).
class TouchControlsDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit TouchControlsDialog(rex::ui::ImGuiDrawer* imgui_drawer);
  ~TouchControlsDialog() override;

 protected:
  void OnDraw(ImGuiIO& io) override;
};

// Whether this platform shows touch controls at all (Android).
bool TouchControlsSupported();

// A menu drawn this frame (called by the menus each frame they are open): while one is, the
// on-screen controls step aside (not drawn, no touches taken) so every touch reaches the menu.
void NoteMenuShown();

// Presses these buttons on the touch controller for a moment ("b", "back+rb", ...), for a menu's
// own touch targets (its button hints).
void PressButtons(const std::string& chord);

// Starts arranging the on-screen controls (a settings row): every button and both
// sticks can be dragged where the thumb wants them, and "Buttons" shows or hides each; "Done" keeps the arrangement in touch_layout and
// hands it to `save` (the settings file), "Default" puts every control back. The game gets no
// input meanwhile.
// `german`: the menu's language, for the hints the Android view draws (else the device's language decides).
void StartLayoutEdit(std::function<void(const std::string& layout)> save, bool german = false);

}  // namespace rex::input::touch
