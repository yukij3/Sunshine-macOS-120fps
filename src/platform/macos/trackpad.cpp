/**
 * @file src/platform/macos/trackpad.cpp
 * @brief Definitions for posting trackpad gestures as macOS events.
 *
 * macOS has no public API for creating gesture events. The event types, field numbers and values below are facts about
 * the system, collected from these sources; no code was taken from them:
 * - WebKit, Tools/TestRunnerShared/spi/CoreGraphicsTestSPI.h (BSD): names and numbers of the event types and fields.
 * - Apple's IOHIDFamily, IOHIDEventTypes.h and IOHIDEventFieldDefs.h: HID event types, fields and phase bits.
 * - Mac Mouse Fix by Noah Nuebling, TouchSimulator.m (MMF License): which fields matter for each gesture, and that the
 *   Dock of macOS 27 reads an attached IOHIDEvent instead of the fields.
 * - InstantSpaceSwitcher by jurplel (MIT): how the Dock of macOS 27 applies the natural scrolling setting.
 * The signs, and when the Dock completes a swipe, were measured on macOS 27.0.1.
 */
// platform includes
#include <dlfcn.h>
#include <mach/mach_time.h>

// standard includes
#include <bit>
#include <cmath>
#include <memory>
#include <type_traits>
#include <utility>

// local includes
#include "src/logging.h"
#include "src/platform/common.h"
#include "trackpad.h"

using namespace std::literals;

namespace platf::trackpad_input {
  namespace {
    constexpr auto EVENT_GESTURE = static_cast<CGEventType>(29);  ///< Gesture delivered to apps.
    constexpr auto EVENT_DOCK_CONTROL = static_cast<CGEventType>(30);  ///< Gesture handled by the Dock.

    constexpr auto FIELD_HID_TYPE = static_cast<CGEventField>(110);  ///< HID event type of a gesture.
    constexpr auto FIELD_ZOOM = static_cast<CGEventField>(113);  ///< Change of the scale factor.
    constexpr auto FIELD_ROTATION = static_cast<CGEventField>(114);  ///< Change of the angle in degrees.
    constexpr auto FIELD_SCROLL_X = static_cast<CGEventField>(118);  ///< Horizontal finger distance of a scroll gesture.
    constexpr auto FIELD_SCROLL_Y = static_cast<CGEventField>(119);  ///< Vertical finger distance of a scroll gesture.
    constexpr auto FIELD_SWIPE_MOTION = static_cast<CGEventField>(123);  ///< Kind of a Dock swipe.
    constexpr auto FIELD_SWIPE_PROGRESS = static_cast<CGEventField>(124);  ///< Distance of a Dock swipe.
    constexpr auto FIELD_SWIPE_VELOCITY_X = static_cast<CGEventField>(129);  ///< Release velocity of a Dock swipe.
    constexpr auto FIELD_SWIPE_VELOCITY_Y = static_cast<CGEventField>(130);  ///< Release velocity of a Dock swipe.
    constexpr auto FIELD_PHASE = static_cast<CGEventField>(132);  ///< Gesture phase.
    constexpr auto FIELD_SWIPE_PROGRESS_BITS = static_cast<CGEventField>(135);  ///< Distance again, as the bits of a float.

    constexpr std::uint32_t HID_ROTATION = 5;  ///< kIOHIDEventTypeRotation.
    constexpr std::uint32_t HID_SCROLL = 6;  ///< kIOHIDEventTypeScroll.
    constexpr std::uint32_t HID_ZOOM = 8;  ///< kIOHIDEventTypeZoom.
    constexpr std::uint32_t HID_VELOCITY = 9;  ///< kIOHIDEventTypeVelocity.
    constexpr std::uint32_t HID_ZOOM_TOGGLE = 22;  ///< kIOHIDEventTypeZoomToggle.
    constexpr std::uint32_t HID_DOCK_SWIPE = 23;  ///< kIOHIDEventTypeDockSwipe.

    constexpr std::uint32_t HID_FIELD_SWIPE_MOTION = HID_DOCK_SWIPE << 16 | 1;  ///< kIOHIDEventFieldDockSwipeMotion.
    constexpr std::uint32_t HID_FIELD_SWIPE_PROGRESS = HID_DOCK_SWIPE << 16 | 2;  ///< kIOHIDEventFieldDockSwipeProgress.
    constexpr std::uint32_t HID_FIELD_SWIPE_FLAVOR = HID_DOCK_SWIPE << 16 | 5;  ///< kIOHIDEventFieldDockSwipeFlavor.
    constexpr std::uint32_t HID_FIELD_VELOCITY_X = HID_VELOCITY << 16 | 0;  ///< kIOHIDEventFieldVelocityX.
    constexpr std::uint32_t HID_FIELD_VELOCITY_Y = HID_VELOCITY << 16 | 1;  ///< kIOHIDEventFieldVelocityY.
    constexpr CFIndex HID_FLAVOR_DOCK = 3;  ///< kIOHIDGestureFlavorDockPrimary.
    constexpr int HID_PHASE_SHIFT = 24;  ///< kIOHIDEventEventOptionPhaseShift.

    /// Finger distance per scrolled point. AppKit turns 1000 units into a whole page swipe. The value is the one Mac
    /// Mouse Fix uses: light flicks turn the page, and short slow drags fall back.
    constexpr double SCROLL_GESTURE_SCALE = 1.67;

    /// Speed in progress per second from which fingers moving back mean that the swipe is called off. Fingers held
    /// still report up to about 0.3, a flick 2 and more.
    constexpr double SWIPE_RETURN_VELOCITY = 0.5;

    /**
     * @brief Release a CoreFoundation object.
     */
    struct cf_release_t {
      /**
       * @brief Release an object.
       *
       * @param object Object to release.
       */
      void operator()(CFTypeRef object) const {
        CFRelease(object);
      }
    };

    using event_ptr = std::unique_ptr<std::remove_pointer_t<CGEventRef>, cf_release_t>;  ///< Owned event.
    using hid_event_t = struct __IOHIDEvent *;  ///< IOHIDEventRef, which has no public header.
    using hid_event_ptr = std::unique_ptr<std::remove_pointer_t<hid_event_t>, cf_release_t>;  ///< Owned HID event.

    /**
     * @brief Private functions that build a HID event and attach it to an event.
     */
    struct hid_api_t {
      hid_event_t (*create)(CFAllocatorRef, std::uint32_t type, std::uint64_t timestamp, std::uint32_t options);  ///< IOHIDEventCreate.
      void (*set_integer)(hid_event_t, std::uint32_t field, CFIndex value);  ///< IOHIDEventSetIntegerValue.
      void (*set_float)(hid_event_t, std::uint32_t field, double value);  ///< IOHIDEventSetFloatValue.
      void (*append)(hid_event_t, hid_event_t child, std::uint32_t options);  ///< IOHIDEventAppendEvent.
      void (*attach)(CGEventRef, hid_event_t);  ///< SLEventSetIOHIDEvent.

      /**
       * @brief Whether every function was found.
       *
       * @return True when HID events can be used.
       */
      bool complete() const {
        return create && set_integer && set_float && append && attach;
      }
    };

    /**
     * @brief Look up the private functions once.
     *
     * @return Functions; those that are missing are null.
     */
    const hid_api_t &hid_api() {
      static const hid_api_t api = []() {
        hid_api_t out {};
        auto find = [](void *library, const char *name, auto &function) {
          function = reinterpret_cast<std::decay_t<decltype(function)>>(dlsym(library, name));
        };
        find(RTLD_DEFAULT, "IOHIDEventCreate", out.create);
        find(RTLD_DEFAULT, "IOHIDEventSetIntegerValue", out.set_integer);
        find(RTLD_DEFAULT, "IOHIDEventSetFloatValue", out.set_float);
        find(RTLD_DEFAULT, "IOHIDEventAppendEvent", out.append);
        if (void *skylight = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY)) {
          find(skylight, "SLEventSetIOHIDEvent", out.attach);
        }
        return out;
      }();
      return api;
    }

    /**
     * @brief Convert a phase to the bit that gesture and scroll events use.
     *
     * @param phase Phase.
     * @return Value of IOHIDEventPhaseBits and CGScrollPhase.
     */
    std::uint32_t phase_bits(phase_e phase) {
      switch (phase) {
        case phase_e::began:
          return 1;
        case phase_e::changed:
          return 2;
        case phase_e::ended:
          return 4;
        case phase_e::cancelled:
          return 8;
        case phase_e::may_begin:
          return 128;
        case phase_e::none:
          break;
      }
      return 0;
    }

    /**
     * @brief Convert a momentum phase to its CoreGraphics value.
     *
     * @param phase Phase.
     * @return Momentum phase.
     */
    CGMomentumScrollPhase momentum_phase(phase_e phase) {
      switch (phase) {
        case phase_e::began:
          return kCGMomentumScrollPhaseBegin;
        case phase_e::changed:
          return kCGMomentumScrollPhaseContinue;
        case phase_e::ended:
        case phase_e::cancelled:
          return kCGMomentumScrollPhaseEnd;
        case phase_e::none:
        case phase_e::may_begin:
          break;
      }
      return kCGMomentumScrollPhaseNone;
    }

    /**
     * @brief Give an event the modifier keys that are held, as a physical trackpad does, and deliver it.
     *
     * @param options Environment.
     * @param event Event, or null when it could not be created.
     */
    void deliver(const options_t &options, const event_ptr &event) {
      if (!event) {
        BOOST_LOG(warning) << "trackpad: cannot create an event"sv;
        return;
      }
      CGEventSetFlags(event.get(), CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState));
      options.post(event.get());
    }

    /**
     * @brief Create an event of a type that has no public constructor.
     *
     * @param type Event type.
     * @return Event at the current pointer position, or null.
     */
    event_ptr make_event(CGEventType type) {
      event_ptr event {CGEventCreate(nullptr)};
      if (event) {
        CGEventSetType(event.get(), type);
      }
      return event;
    }

    /**
     * @brief Create a gesture event for apps.
     *
     * @param hid_type HID event type.
     * @param phase Gesture phase.
     * @return Event, or null.
     */
    event_ptr make_gesture(std::uint32_t hid_type, phase_e phase) {
      auto event = make_event(EVENT_GESTURE);
      if (event) {
        CGEventSetIntegerValueField(event.get(), FIELD_HID_TYPE, hid_type);
        CGEventSetIntegerValueField(event.get(), FIELD_PHASE, phase_bits(phase));
      }
      return event;
    }

    /**
     * @brief Describe a Dock swipe in the fields of its event.
     *
     * In the fields, progress is positive towards the next Space, which is where fingers moving left lead.
     *
     * @param event Event to complete.
     * @param swipe Swipe step.
     */
    void set_swipe_fields(CGEventRef event, const swipe_t &swipe) {
      const auto progress = -swipe.progress;
      CGEventSetIntegerValueField(event, FIELD_HID_TYPE, HID_DOCK_SWIPE);
      CGEventSetIntegerValueField(event, FIELD_PHASE, phase_bits(swipe.phase));
      CGEventSetIntegerValueField(event, FIELD_SWIPE_MOTION, static_cast<int>(swipe.kind));
      CGEventSetDoubleValueField(event, FIELD_SWIPE_PROGRESS, progress);
      CGEventSetIntegerValueField(event, FIELD_SWIPE_PROGRESS_BITS, std::bit_cast<std::uint32_t>(static_cast<float>(progress)));
      if (swipe.phase == phase_e::ended || swipe.phase == phase_e::cancelled) {
        CGEventSetDoubleValueField(event, FIELD_SWIPE_VELOCITY_X, -swipe.velocity);
        CGEventSetDoubleValueField(event, FIELD_SWIPE_VELOCITY_Y, -swipe.velocity);
      }
    }

    /**
     * @brief Describe a Dock swipe in a HID event attached to its event.
     *
     * @param event Event to complete.
     * @param swipe Swipe step, in the direction of the fingers.
     * @return False when the HID event could not be created.
     */
    bool set_swipe_payload(CGEventRef event, const swipe_t &swipe) {
      const auto &api = hid_api();
      const auto now = mach_absolute_time();
      hid_event_ptr payload {api.create(kCFAllocatorDefault, HID_DOCK_SWIPE, now, phase_bits(swipe.phase) << HID_PHASE_SHIFT)};
      if (!payload) {
        return false;
      }
      api.set_integer(payload.get(), HID_FIELD_SWIPE_MOTION, static_cast<int>(swipe.kind));
      api.set_integer(payload.get(), HID_FIELD_SWIPE_FLAVOR, HID_FLAVOR_DOCK);
      api.set_float(payload.get(), HID_FIELD_SWIPE_PROGRESS, swipe.progress);
      if (swipe.phase == phase_e::ended || swipe.phase == phase_e::cancelled) {
        if (hid_event_ptr velocity {api.create(kCFAllocatorDefault, HID_VELOCITY, now, 0)}) {
          api.set_float(velocity.get(), HID_FIELD_VELOCITY_X, swipe.velocity);
          api.set_float(velocity.get(), HID_FIELD_VELOCITY_Y, swipe.velocity);
          api.append(payload.get(), velocity.get(), 0);
        }
      }
      api.attach(event, payload.get());
      return true;
    }

    /**
     * @brief Read the natural scrolling setting of the host.
     *
     * @return True when it is on, which is the default.
     */
    bool natural_scrolling_enabled() {
      CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
      Boolean valid = false;
      const auto value = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"), kCFPreferencesCurrentApplication, &valid);
      return !valid || value;
    }
  }  // namespace

  options_t system_options() {
    options_t options;
    options.post = [](CGEventRef event) {
      CGEventPost(kCGHIDEventTap, event);
    };
    options.swipe_format = swipe_format_e::event_fields;
    if (__builtin_available(macOS 27.0, *)) {
      options.swipe_format = swipe_format_e::hid_payload;
    }
    options.natural_scrolling = natural_scrolling_enabled;
    return options;
  }

  std::int32_t point_accumulator_t::add(double delta) {
    if (delta * remainder < 0) {
      remainder = 0;
    }
    remainder += delta;
    const auto whole = std::trunc(remainder);
    remainder -= whole;
    return static_cast<std::int32_t>(whole);
  }

  injector_t::injector_t(options_t options):
      options {std::move(options)} {
  }

  std::uint32_t injector_t::capabilities() const {
    std::uint32_t out = CAP_SCROLL | CAP_MAGNIFY | CAP_ROTATE | CAP_SMART_ZOOM;
    if (options.swipe_format == swipe_format_e::event_fields || hid_api().complete()) {
      out |= CAP_SWIPE;
    }
    return out;
  }

  void injector_t::scroll(const scroll_t &event) {
    if (event.phase == phase_e::began || event.momentum == phase_e::began) {
      scroll_x.reset();
      scroll_y.reset();
    }
    const auto dx = scroll_x.add(event.dx);
    const auto dy = scroll_y.add(event.dy);
    const auto step = event.momentum == phase_e::none ? event.phase : event.momentum;
    // A step of less than a point so far stays in the accumulators.
    if (dx != 0 || dy != 0 || (step != phase_e::changed && step != phase_e::none)) {
      post_wheel(event, dx, dy);
    }

    // A trackpad reports the fingers a second time, as a gesture. Apps scroll by the wheel event, but AppKit takes the
    // distance and speed of a swipe between pages from the gesture; without it every swipe falls back.
    if (event.phase != phase_e::none) {
      auto gesture = make_gesture(HID_SCROLL, event.phase);
      if (gesture) {
        CGEventSetDoubleValueField(gesture.get(), FIELD_SCROLL_X, event.dx * SCROLL_GESTURE_SCALE);
        CGEventSetDoubleValueField(gesture.get(), FIELD_SCROLL_Y, event.dy * SCROLL_GESTURE_SCALE);
      }
      deliver(options, gesture);
    }
  }

  void injector_t::post_wheel(const scroll_t &event, std::int32_t dx, std::int32_t dy) {
    event_ptr scroll {CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, dy, dx)};
    if (scroll) {
      CGEventSetIntegerValueField(scroll.get(), kCGScrollWheelEventIsContinuous, 1);
      CGEventSetIntegerValueField(scroll.get(), kCGScrollWheelEventScrollPhase, phase_bits(event.phase));
      CGEventSetIntegerValueField(scroll.get(), kCGScrollWheelEventMomentumPhase, momentum_phase(event.momentum));
    }
    deliver(options, scroll);
  }

  void injector_t::magnify(const magnify_t &event) {
    auto gesture = make_gesture(HID_ZOOM, event.phase);
    if (gesture) {
      CGEventSetDoubleValueField(gesture.get(), FIELD_ZOOM, event.delta);
    }
    deliver(options, gesture);
  }

  void injector_t::rotate(const rotate_t &event) {
    auto gesture = make_gesture(HID_ROTATION, event.phase);
    if (gesture) {
      CGEventSetDoubleValueField(gesture.get(), FIELD_ROTATION, event.delta);
    }
    deliver(options, gesture);
  }

  void injector_t::smart_zoom() {
    deliver(options, make_gesture(HID_ZOOM_TOGGLE, phase_e::none));
  }

  void injector_t::swipe(const swipe_t &event) {
    auto swipe = event;
    // The Dock completes every swipe that ends, in the direction of its progress, and uses the velocity only for the
    // speed of the animation. A trackpad reports cancelled when the fingers were moving back.
    if (swipe.phase == phase_e::ended && swipe.progress * swipe.velocity < 0 && std::abs(swipe.velocity) >= SWIPE_RETURN_VELOCITY) {
      swipe.phase = phase_e::cancelled;
    }

    auto control = make_event(EVENT_DOCK_CONTROL);
    if (control) {
      if (options.swipe_format == swipe_format_e::hid_payload) {
        // The Dock negates the payload when natural scrolling is off. The client has already applied its own setting.
        if (swipe.phase == phase_e::began) {
          swipe_reversed = !options.natural_scrolling();
        }
        if (swipe_reversed) {
          swipe.progress = -swipe.progress;
          swipe.velocity = -swipe.velocity;
        }
        if (!set_swipe_payload(control.get(), swipe)) {
          control.reset();
        }
      } else {
        set_swipe_fields(control.get(), swipe);
      }
    }
    deliver(options, control);
  }
}  // namespace platf::trackpad_input

namespace platf {
  std::unique_ptr<trackpad::injector_t> make_trackpad_injector() {
    return std::make_unique<trackpad_input::injector_t>();
  }
}  // namespace platf
