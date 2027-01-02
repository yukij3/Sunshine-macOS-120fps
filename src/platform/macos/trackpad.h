/**
 * @file src/platform/macos/trackpad.h
 * @brief Declarations for posting trackpad gestures as macOS events.
 */
#pragma once

// platform includes
#include <ApplicationServices/ApplicationServices.h>

// standard includes
#include <functional>

// local includes
#include "src/trackpad.h"

namespace platf::trackpad_input {
  using namespace ::trackpad;

  /**
   * @brief How the Dock reads the swipe events it receives.
   */
  enum class swipe_format_e {
    event_fields,  ///< From the fields of the event (before macOS 27).
    hid_payload,  ///< From the IOHIDEvent attached to the event (macOS 27 and newer).
  };

  /**
   * @brief Environment of an injector. Tests replace it to look at events without posting them.
   */
  struct options_t {
    std::function<void(CGEventRef)> post;  ///< Delivers an event; the caller keeps ownership.
    swipe_format_e swipe_format;  ///< What the Dock of this macOS version reads.
    std::function<bool()> natural_scrolling;  ///< Whether natural scrolling is on in the host's settings.
  };

  /**
   * @brief Options for the running system: events go to the HID event tap, like those of the virtual mouse.
   *
   * @return Options.
   */
  options_t system_options();

  /**
   * @brief Turns fractional distances into whole points and carries what is left over to the next event.
   */
  class point_accumulator_t {
  public:
    /**
     * @brief Add a distance. A change of direction drops the remainder.
     *
     * @param delta Distance in points.
     * @return Whole points to scroll now.
     */
    std::int32_t add(double delta);

    /**
     * @brief Forget the remainder.
     */
    void reset() {
      remainder = 0;
    }

  private:
    double remainder = 0;  ///< Distance not scrolled yet, less than one point.
  };

  /**
   * @brief Plays gestures by posting CoreGraphics events.
   */
  class injector_t: public ::trackpad::injector_t {
  public:
    /**
     * @brief Create an injector.
     *
     * @param options Environment.
     */
    explicit injector_t(options_t options = system_options());

    std::uint32_t capabilities() const override;
    void scroll(const scroll_t &event) override;
    void magnify(const magnify_t &event) override;
    void rotate(const rotate_t &event) override;
    void smart_zoom() override;
    void swipe(const swipe_t &event) override;

  private:
    /**
     * @brief Post the scroll wheel event of a scroll step.
     *
     * @param event Scroll step.
     * @param dx Whole points to scroll horizontally.
     * @param dy Whole points to scroll vertically.
     */
    void post_wheel(const scroll_t &event, std::int32_t dx, std::int32_t dy);

    options_t options;  ///< Environment.
    point_accumulator_t scroll_x;  ///< Horizontal scroll remainder.
    point_accumulator_t scroll_y;  ///< Vertical scroll remainder.
    bool swipe_reversed = false;  ///< The Dock will negate the open swipe's progress (natural scrolling is off).
  };
}  // namespace platf::trackpad_input
