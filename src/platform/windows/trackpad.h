/**
 * @file src/platform/windows/trackpad.h
 * @brief Declarations for playing trackpad gestures as Windows mouse wheel and keyboard input.
 */
#pragma once

// platform includes
#include <Windows.h>

// standard includes
#include <functional>
#include <span>
#include <vector>

// local includes
#include "src/trackpad.h"

namespace platf::trackpad_input {
  using namespace ::trackpad;

  constexpr double WHEEL_UNITS_PER_POINT = 2.0;  ///< Wheel units per scrolled point: a notch of 120 units is 60 points.
  constexpr double ZOOM_PER_NOTCH = 1.1;  ///< Scale factor that apps usually apply for a wheel notch with Ctrl held.
  constexpr std::int32_t ZOOM_STEP = WHEEL_DELTA / 4;  ///< Smallest zoom step that is sent, in wheel units.

  /**
   * @brief Environment of an injector. Tests replace it to look at the input without sending it.
   */
  struct options_t {
    std::function<UINT(std::span<INPUT>)> send;  ///< Inserts input events as one block; returns how many were inserted.
    std::function<bool(int)> key_down;  ///< Whether a virtual key is held.
    std::function<bool()> task_view_open;  ///< Whether Task View is shown.
    std::function<bool()> keyboard_allowed;  ///< Whether clients may use the keyboard; swipes press shortcuts.
    std::function<bool()> high_resolution;  ///< Whether apps may get parts of a wheel notch.
  };

  /**
   * @brief Options for the running system.
   *
   * @return Options.
   */
  options_t system_options();

  /**
   * @brief Plays gestures with SendInput, like the virtual mouse and keyboard.
   *
   * Windows has no documented, released way to create touchpad gestures without a driver. Scrolling and pinching become
   * wheel input, which is also what Windows makes of a touchpad for most apps. A swipe becomes the matching keyboard
   * shortcut when it is completed, so a cancelled swipe does nothing.
   */
  class injector_t: public ::trackpad::injector_t {
  public:
    /**
     * @brief Create an injector.
     *
     * @param options Environment.
     */
    explicit injector_t(options_t options = system_options());

    /**
     * @brief Release Ctrl if a pinch still holds it.
     */
    ~injector_t() override;

    injector_t(const injector_t &) = delete;
    injector_t &operator=(const injector_t &) = delete;

    std::uint32_t capabilities() const override;
    void scroll(const scroll_t &event) override;
    void magnify(const magnify_t &event) override;
    void rotate(const rotate_t &event) override;
    void smart_zoom() override;
    void swipe(const swipe_t &event) override;

  private:
    /**
     * @brief Press a shortcut and release it again, as one block of input.
     *
     * Modifiers that the user holds already are left alone. Nothing is pressed while another modifier is held, since
     * that would be a different shortcut.
     *
     * @param modifiers Virtual keys to hold.
     * @param key Virtual key to press while they are held, or 0 for none.
     */
    void press_shortcut(std::initializer_list<WORD> modifiers, WORD key);

    /**
     * @brief Hold Ctrl for the open pinch, unless the user holds it.
     */
    void hold_ctrl();

    /**
     * @brief Release Ctrl if this injector holds it. Tried again with the next gesture step when Windows refuses.
     */
    void release_ctrl();

    options_t options;  ///< Environment.
    point_accumulator_t scroll_x;  ///< Horizontal scroll remainder.
    point_accumulator_t scroll_y;  ///< Vertical scroll remainder.
    point_accumulator_t zoom;  ///< Zoom remainder.
    bool zooming = false;  ///< The open pinch has zoomed.
    bool ctrl_held = false;  ///< This injector pressed Ctrl and has to release it.
  };
}  // namespace platf::trackpad_input
