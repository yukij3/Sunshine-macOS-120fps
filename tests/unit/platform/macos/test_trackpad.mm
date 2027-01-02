/**
 * @file tests/unit/platform/macos/test_trackpad.mm
 * @brief Test the macOS events that trackpad gestures become.
 */

// Only compile these tests on macOS
#ifdef __APPLE__

  // test includes
  #include "../../../tests_common.h"

  // platform includes
  #import <AppKit/AppKit.h>

  // standard includes
  #include <chrono>
  #include <cstdlib>
  #include <map>
  #include <memory>
  #include <string>
  #include <string_view>
  #include <thread>
  #include <vector>

  // local includes
  #include "src/platform/macos/trackpad.h"

extern "C" CFTypeRef CGEventCopyIOHIDEvent(CGEventRef event);  ///< Private: the HID event attached to an event.
extern "C" CFIndex IOHIDEventGetIntegerValue(CFTypeRef event, std::uint32_t field);  ///< Private: read a HID event field.
extern "C" double IOHIDEventGetFloatValue(CFTypeRef event, std::uint32_t field);  ///< Private: read a HID event field.
extern "C" std::uint32_t IOHIDEventGetPhase(CFTypeRef event);  ///< Private: phase bits of a HID event.
extern "C" CFArrayRef IOHIDEventGetChildren(CFTypeRef event);  ///< Private: events attached to a HID event.

namespace {
  using namespace std::chrono_literals;
  using platf::trackpad_input::point_accumulator_t;
  using platf::trackpad_input::swipe_format_e;
  using trackpad::phase_e;
  using trackpad::swipe_kind_e;

  /**
   * @brief What AppKit reads from the gesture event of a finger scroll.
   */
  struct scroll_gesture_t {
    std::int64_t phase = 0;  ///< Phase bits.
    double dx = 0;  ///< Horizontal finger distance.
    double dy = 0;  ///< Vertical finger distance.
  };

  /**
   * @brief An injector whose events are kept instead of posted.
   */
  struct MacosTrackpadTest: BaseTest {
    void TearDown() override {
      clear();
      BaseTest::TearDown();
    }

    /**
     * @brief Create the injector under test.
     *
     * @param format How swipes are described.
     * @return Injector.
     */
    std::unique_ptr<platf::trackpad_input::injector_t> make(swipe_format_e format = swipe_format_e::hid_payload) {
      platf::trackpad_input::options_t options;
      options.post = [this](CGEventRef event) {
        // The window server hands out a copy made from the serialized event, so look at one too.
        CFDataRef data = CGEventCreateData(kCFAllocatorDefault, event);
        events.push_back(CGEventCreateFromData(kCFAllocatorDefault, data));
        CFRelease(data);
      };
      options.swipe_format = format;
      options.natural_scrolling = [this]() {
        return natural;
      };
      return std::make_unique<platf::trackpad_input::injector_t>(std::move(options));
    }

    /**
     * @brief Forget the events so far.
     */
    void clear() {
      for (auto event : events) {
        CFRelease(event);
      }
      events.clear();
    }

    /**
     * @brief Get the only event since the last call, as an app would see it.
     *
     * @return AppKit event, or nil when there was not exactly one.
     */
    NSEvent *take() {
      NSEvent *out = events.size() == 1 ? [NSEvent eventWithCGEvent:events[0]] : nil;
      clear();
      return out;
    }

    /**
     * @brief Split off the scroll gesture that follows the wheel event of a finger scroll.
     *
     * @return Values of the gesture; its phase is zero when the last event is not a scroll gesture.
     */
    scroll_gesture_t take_gesture() {
      scroll_gesture_t out;
      if (!events.empty() && CGEventGetType(events.back()) == 29 && CGEventGetIntegerValueField(events.back(), static_cast<CGEventField>(110)) == 6) {
        out.phase = CGEventGetIntegerValueField(events.back(), static_cast<CGEventField>(132));
        out.dx = CGEventGetDoubleValueField(events.back(), static_cast<CGEventField>(118));
        out.dy = CGEventGetDoubleValueField(events.back(), static_cast<CGEventField>(119));
        CFRelease(events.back());
        events.pop_back();
      }
      return out;
    }

    std::vector<CGEventRef> events;  ///< Events that were posted.
    bool natural = true;  ///< Host's natural scrolling setting.
  };

  TEST(MacosTrackpadAccumulatorTest, CarriesFractionsAndResetsOnADirectionChange) {
    point_accumulator_t axis;
    EXPECT_EQ(axis.add(0.4), 0);
    EXPECT_EQ(axis.add(0.4), 0);
    EXPECT_EQ(axis.add(0.4), 1);
    EXPECT_EQ(axis.add(2.5), 2);  // 0.2 left over, now 0.7
    EXPECT_EQ(axis.add(0), 0);
    EXPECT_EQ(axis.add(-0.9), 0);  // the 0.7 is dropped
    EXPECT_EQ(axis.add(-0.2), -1);
    axis.add(-0.8);
    axis.reset();
    EXPECT_EQ(axis.add(-0.9), 0);

    int total = 0;
    axis.reset();
    for (int i = 0; i < 256; ++i) {
      total += axis.add(1.0 / 256);
    }
    EXPECT_EQ(total, 1);
  }

  TEST_F(MacosTrackpadTest, ScrollsWithPhasesAndMomentum) {
    auto injector = make();
    const std::map<phase_e, NSEventPhase> phases {
      {phase_e::may_begin, NSEventPhaseMayBegin},
      {phase_e::began, NSEventPhaseBegan},
      {phase_e::changed, NSEventPhaseChanged},
      {phase_e::ended, NSEventPhaseEnded},
      {phase_e::cancelled, NSEventPhaseCancelled},
    };
    for (const auto &[phase, expected] : phases) {
      injector->scroll({.phase = phase, .dx = 3, .dy = -7});
      take_gesture();
      NSEvent *event = take();
      ASSERT_NE(event, nil);
      EXPECT_EQ(event.type, NSEventTypeScrollWheel);
      EXPECT_EQ(event.phase, expected);
      EXPECT_EQ(event.momentumPhase, NSEventPhaseNone);
      EXPECT_TRUE(event.hasPreciseScrollingDeltas);
      EXPECT_DOUBLE_EQ(event.scrollingDeltaX, 3);
      EXPECT_DOUBLE_EQ(event.scrollingDeltaY, -7);
    }
    for (const auto phase : {phase_e::began, phase_e::changed, phase_e::ended}) {
      injector->scroll({.momentum = phase, .dy = 2});
      NSEvent *event = take();
      ASSERT_NE(event, nil);
      EXPECT_EQ(event.phase, NSEventPhaseNone);
      EXPECT_EQ(event.momentumPhase, phases.at(phase));
      EXPECT_DOUBLE_EQ(event.scrollingDeltaY, 2);
    }
    // macOS has no cancelled momentum: it ends.
    injector->scroll({.momentum = phase_e::cancelled});
    EXPECT_EQ(take().momentumPhase, NSEventPhaseEnded);
  }

  TEST_F(MacosTrackpadTest, KeepsFractionsOfAPointWithoutLosingPhases) {
    auto injector = make();
    const auto finger = [&](phase_e phase, double dy) {
      injector->scroll({.phase = phase, .dy = dy});
      EXPECT_NE(take_gesture().phase, 0) << "the fingers are reported even when nothing scrolls";
    };
    finger(phase_e::began, 0.5);
    EXPECT_EQ(take().phase, NSEventPhaseBegan);
    finger(phase_e::changed, 0.25);
    EXPECT_TRUE(events.empty());
    finger(phase_e::changed, 0.25);
    EXPECT_DOUBLE_EQ(take().scrollingDeltaY, 1);
    finger(phase_e::changed, 0.75);
    EXPECT_TRUE(events.empty());
    finger(phase_e::ended, 0);
    EXPECT_EQ(take().phase, NSEventPhaseEnded);

    // A new gesture does not inherit the remainder.
    finger(phase_e::began, 0.5);
    EXPECT_DOUBLE_EQ(take().scrollingDeltaY, 0);

    // Steps without any phase scroll like a wheel that reports points.
    injector->scroll({.dx = 0.25});
    EXPECT_TRUE(events.empty());
    injector->scroll({.dx = 4});
    NSEvent *event = take();
    EXPECT_EQ(event.phase, NSEventPhaseNone);
    EXPECT_DOUBLE_EQ(event.scrollingDeltaX, 4);
  }

  TEST_F(MacosTrackpadTest, ReportsTheFingersOfAScrollAsAGesture) {
    auto injector = make();
    const std::map<phase_e, std::int64_t> phases {
      {phase_e::may_begin, 128},
      {phase_e::began, 1},
      {phase_e::changed, 2},
      {phase_e::ended, 4},
      {phase_e::cancelled, 8},
    };
    for (const auto &[phase, expected] : phases) {
      injector->scroll({.phase = phase, .dx = 10.5, .dy = -2});
      ASSERT_EQ(events.size(), 2u);
      EXPECT_EQ(CGEventGetType(events[0]), kCGEventScrollWheel);
      const auto gesture = take_gesture();
      EXPECT_EQ(gesture.phase, expected);
      EXPECT_NEAR(gesture.dx, 17.535, 1e-3) << "not rounded to whole points";
      EXPECT_NEAR(gesture.dy, -3.34, 1e-3);
      clear();
    }

    // No fingers are on the trackpad during momentum, nor on a wheel.
    for (const auto phase : {phase_e::began, phase_e::changed, phase_e::ended}) {
      injector->scroll({.momentum = phase, .dx = 5});
      EXPECT_EQ(events.size(), 1u);
      EXPECT_EQ(take().type, NSEventTypeScrollWheel);
    }
    injector->scroll({.dx = 5});
    EXPECT_EQ(events.size(), 1u);
  }

  TEST_F(MacosTrackpadTest, MagnifiesRotatesAndSmartZooms) {
    auto injector = make();
    injector->magnify({phase_e::changed, 0.25});
    NSEvent *event = take();
    EXPECT_EQ(event.type, NSEventTypeMagnify);
    EXPECT_EQ(event.phase, NSEventPhaseChanged);
    EXPECT_NEAR(event.magnification, 0.25, 1e-6);

    injector->rotate({phase_e::began, -7.5});
    event = take();
    EXPECT_EQ(event.type, NSEventTypeRotate);
    EXPECT_EQ(event.phase, NSEventPhaseBegan);
    EXPECT_NEAR(event.rotation, -7.5, 1e-6);

    injector->smart_zoom();
    EXPECT_EQ(take().type, NSEventTypeSmartMagnify);
  }

  /**
   * @brief What the Dock of macOS 27 reads from a swipe event.
   */
  struct swipe_payload_t {
    std::uint32_t phase = 0;  ///< Phase bits.
    CFIndex motion = 0;  ///< Swipe kind.
    CFIndex flavor = 0;  ///< Who handles the swipe.
    double progress = 0;  ///< Distance.
    double velocity = 0;  ///< Release velocity.
  };

  /**
   * @brief Read the HID event attached to an event.
   *
   * @param event Event.
   * @return Payload; empty when there is none.
   */
  swipe_payload_t read_payload(CGEventRef event) {
    swipe_payload_t out;
    if (CFTypeRef hid = CGEventCopyIOHIDEvent(event)) {
      out.phase = IOHIDEventGetPhase(hid);
      out.motion = IOHIDEventGetIntegerValue(hid, 23 << 16 | 1);
      out.flavor = IOHIDEventGetIntegerValue(hid, 23 << 16 | 5);
      out.progress = IOHIDEventGetFloatValue(hid, 23 << 16 | 2);
      if (CFArrayRef children = IOHIDEventGetChildren(hid); children && CFArrayGetCount(children) == 1) {
        out.velocity = IOHIDEventGetFloatValue(CFArrayGetValueAtIndex(children, 0), 9 << 16);
      }
      CFRelease(hid);
    }
    return out;
  }

  TEST_F(MacosTrackpadTest, AttachesSwipesForTheDock) {
    auto injector = make();
    if (!(injector->capabilities() & trackpad::CAP_SWIPE)) {
      GTEST_SKIP() << "this macOS version has no HID event functions";
    }
    EXPECT_EQ(injector->capabilities(), 0x1Fu);

    injector->swipe({swipe_kind_e::vertical, phase_e::began, 0.125, 9});
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(CGEventGetType(events[0]), 30);
    auto payload = read_payload(events[0]);
    EXPECT_EQ(payload.phase, 1u);
    EXPECT_EQ(payload.motion, 2);
    EXPECT_EQ(payload.flavor, 3);
    EXPECT_DOUBLE_EQ(payload.progress, 0.125);
    EXPECT_DOUBLE_EQ(payload.velocity, 0) << "only the release has a velocity";
    clear();

    injector->swipe({swipe_kind_e::vertical, phase_e::ended, 0.5, 3});
    payload = read_payload(events.at(0));
    EXPECT_EQ(payload.phase, 4u);
    EXPECT_DOUBLE_EQ(payload.progress, 0.5);
    EXPECT_DOUBLE_EQ(payload.velocity, 3);
  }

  TEST_F(MacosTrackpadTest, UndoesTheDocksReversalForTheWholeSwipe) {
    auto injector = make();
    if (!(injector->capabilities() & trackpad::CAP_SWIPE)) {
      GTEST_SKIP() << "this macOS version has no HID event functions";
    }
    natural = false;
    injector->swipe({swipe_kind_e::horizontal, phase_e::began, 0.25, 0});
    natural = true;  // a change takes effect with the next swipe
    injector->swipe({swipe_kind_e::horizontal, phase_e::ended, 0.5, 3});
    injector->swipe({swipe_kind_e::horizontal, phase_e::began, 0.25, 0});
    ASSERT_EQ(events.size(), 3u);
    EXPECT_DOUBLE_EQ(read_payload(events[0]).progress, -0.25);
    EXPECT_DOUBLE_EQ(read_payload(events[1]).progress, -0.5);
    EXPECT_DOUBLE_EQ(read_payload(events[1]).velocity, -3);
    EXPECT_DOUBLE_EQ(read_payload(events[2]).progress, 0.25);
  }

  TEST_F(MacosTrackpadTest, CancelsASwipeReleasedWhileMovingBack) {
    auto injector = make(swipe_format_e::event_fields);
    const auto released = [&](double progress, double velocity) {
      clear();
      injector->swipe({swipe_kind_e::horizontal, phase_e::ended, progress, velocity});
      return CGEventGetIntegerValueField(events.at(0), static_cast<CGEventField>(132));
    };
    EXPECT_EQ(released(0.5, 2), 4);
    EXPECT_EQ(released(0.5, 0), 4);
    EXPECT_EQ(released(0.5, -0.3), 4) << "fingers held still tremble";
    EXPECT_EQ(released(0.5, -2), 8);
    EXPECT_EQ(released(-0.5, 2), 8);
    EXPECT_EQ(released(-0.5, -2), 4);
  }

  TEST_F(MacosTrackpadTest, DescribesSwipesInFieldsBeforeMacos27) {
    auto injector = make(swipe_format_e::event_fields);
    EXPECT_EQ(injector->capabilities(), 0x1Fu);
    injector->swipe({swipe_kind_e::pinch, phase_e::ended, -0.5, -2});
    ASSERT_EQ(events.size(), 1u);
    const auto integer = [&](int field) {
      return CGEventGetIntegerValueField(events[0], static_cast<CGEventField>(field));
    };
    const auto number = [&](int field) {
      return CGEventGetDoubleValueField(events[0], static_cast<CGEventField>(field));
    };
    EXPECT_EQ(CGEventGetType(events[0]), 30);
    EXPECT_EQ(integer(110), 23);
    EXPECT_EQ(integer(123), 3);
    EXPECT_EQ(integer(132), 4);
    EXPECT_EQ(integer(135), 0x3F000000);
    EXPECT_DOUBLE_EQ(number(124), 0.5);
    EXPECT_DOUBLE_EQ(number(129), 2);
    EXPECT_DOUBLE_EQ(number(130), 2);
  }

  // Plays a real gesture on the desktop when SUNSHINE_TEST_TRACKPAD_GESTURE names one. Without it nothing is posted.
  // Names: space-left, space-right, mission-control, app-expose, show-desktop, launchpad; each completes, so run the
  // opposite one to return. Add "-cancel" to call the swipe off half way, which leaves the desktop as it was.
  TEST(MacosTrackpadManualTest, PlaysASwipeOnTheDesktopWhenAsked) {
    const char *name = std::getenv("SUNSHINE_TEST_TRACKPAD_GESTURE");
    if (!name || !*name) {
      GTEST_SKIP() << "set SUNSHINE_TEST_TRACKPAD_GESTURE to play a swipe on this desktop";
    }
    const std::map<std::string_view, std::pair<swipe_kind_e, double>> swipes {
      {"space-left", {swipe_kind_e::horizontal, 1}},
      {"space-right", {swipe_kind_e::horizontal, -1}},
      {"mission-control", {swipe_kind_e::vertical, 1}},
      {"app-expose", {swipe_kind_e::vertical, -1}},
      {"show-desktop", {swipe_kind_e::pinch, 1}},
      {"launchpad", {swipe_kind_e::pinch, -1}},
    };
    std::string_view wanted {name};
    const bool cancel = wanted.ends_with("-cancel");
    if (cancel) {
      wanted.remove_suffix(std::string_view {"-cancel"}.size());
    }
    const auto found = swipes.find(wanted);
    ASSERT_NE(found, swipes.end()) << "unknown gesture " << name;
    ASSERT_TRUE(CGPreflightPostEventAccess()) << "the terminal needs the Accessibility permission";

    const auto [kind, direction] = found->second;
    platf::trackpad_input::injector_t injector;
    constexpr int steps = 30;
    for (int i = 1; i <= steps; ++i) {
      injector.swipe({kind, i == 1 ? phase_e::began : phase_e::changed, direction * 0.8 * i / steps, 0});
      std::this_thread::sleep_for(8ms);
    }
    injector.swipe({kind, cancel ? phase_e::cancelled : phase_e::ended, direction * 0.8, cancel ? 0 : direction * 3});
    std::this_thread::sleep_for(500ms);
  }
}  // namespace

#endif
