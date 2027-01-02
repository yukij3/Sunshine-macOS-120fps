/**
 * @file tests/unit/platform/windows/test_trackpad.cpp
 * @brief Test which mouse wheel and keyboard input trackpad gestures become on Windows.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <chrono>
  #include <cstdlib>
  #include <memory>
  #include <set>
  #include <string>
  #include <thread>
  #include <vector>

  // local includes
  #include "src/platform/windows/trackpad.h"

namespace {
  using namespace std::chrono_literals;
  using trackpad::phase_e;
  using trackpad::swipe_kind_e;

  /**
   * @brief An injector whose input is written down instead of sent.
   */
  struct WindowsTrackpadTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      platf::trackpad_input::options_t options;
      options.send = [this](std::span<INPUT> events) {
        if (refuse) {
          return 0u;
        }
        const auto count = std::min(events.size(), accept);
        accept = SIZE_MAX;
        for (const auto &event : events.first(count)) {
          log.push_back(describe(event));
        }
        return static_cast<UINT>(count);
      };
      options.key_down = [this](int key) {
        return user_keys.contains(key) || held.contains(key);
      };
      options.task_view_open = [this]() {
        return task_view;
      };
      options.keyboard_allowed = [this]() {
        return keyboard;
      };
      options.high_resolution = [this]() {
        return high_resolution;
      };
      injector = std::make_shared<platf::trackpad_input::injector_t>(std::move(options));
    }

    /**
     * @brief Write down an event and keep track of the held keys.
     *
     * @param event Input event.
     * @return Text such as "wheel 120", "+ctrl" or "-ctrl".
     */
    std::string describe(const INPUT &event) {
      if (event.type == INPUT_MOUSE) {
        const auto units = std::to_string(static_cast<std::int32_t>(event.mi.mouseData));
        return (event.mi.dwFlags == MOUSEEVENTF_WHEEL ? "wheel " : event.mi.dwFlags == MOUSEEVENTF_HWHEEL ? "hwheel " : "mouse? ") + units;
      }
      const bool release = event.ki.dwFlags & KEYEVENTF_KEYUP;
      if (release) {
        held.erase(event.ki.wVk);
      } else {
        held.insert(event.ki.wVk);
      }
      const auto name = [&event]() -> std::string {
        switch (event.ki.wVk) {
          case VK_CONTROL:
            return "ctrl";
          case VK_LWIN:
            return "win";
          case VK_LEFT:
            return "left";
          case VK_RIGHT:
            return "right";
          case VK_TAB:
            return "tab";
          default:
            return {static_cast<char>(event.ki.wVk)};
        }
      };
      return (release ? "-" : "+") + name();
    }

    /**
     * @brief Get the input since the last call.
     *
     * @return Events, joined with spaces.
     */
    std::string take() {
      std::string out;
      for (const auto &event : log) {
        out += (out.empty() ? "" : " ") + event;
      }
      log.clear();
      return out;
    }

    /**
     * @brief Complete a swipe.
     *
     * @param kind Kind.
     * @param progress Final progress.
     * @param velocity Final velocity.
     * @return Input it caused.
     */
    std::string swipe(swipe_kind_e kind, double progress, double velocity = 0) {
      injector->swipe({kind, phase_e::began, 0, 0});
      injector->swipe({kind, phase_e::changed, progress, velocity});
      EXPECT_EQ(take(), "") << "a swipe acts only when it is completed";
      injector->swipe({kind, phase_e::ended, progress, velocity});
      EXPECT_TRUE(held.empty());
      return take();
    }

    std::shared_ptr<platf::trackpad_input::injector_t> injector;  ///< Injector under test.
    std::vector<std::string> log;  ///< Input so far.
    std::set<int> held;  ///< Keys that the injector holds.
    std::set<int> user_keys;  ///< Keys that the user holds.
    std::size_t accept = SIZE_MAX;  ///< Events of the next block that Windows accepts.
    bool refuse = false;  ///< Windows accepts nothing.
    bool task_view = false;  ///< Task View is open.
    bool keyboard = true;  ///< Clients may use the keyboard.
    bool high_resolution = true;  ///< High resolution scrolling is on.
  };

  TEST_F(WindowsTrackpadTest, OffersWhatItCanPlay) {
    EXPECT_EQ(injector->capabilities(), trackpad::CAP_SCROLL | trackpad::CAP_MAGNIFY | trackpad::CAP_SWIPE);
    keyboard = false;
    EXPECT_EQ(injector->capabilities(), trackpad::CAP_SCROLL | trackpad::CAP_MAGNIFY);
  }

  TEST_F(WindowsTrackpadTest, ScrollsInPartsOfANotch) {
    injector->scroll({.phase = phase_e::began, .dy = 1});
    EXPECT_EQ(take(), "wheel 2");
    // Content moves with the fingers: to the right is towards the left end.
    injector->scroll({.phase = phase_e::changed, .dx = 30, .dy = -60});
    EXPECT_EQ(take(), "wheel -120 hwheel -60");
    injector->scroll({.phase = phase_e::changed, .dy = -0.25});
    EXPECT_EQ(take(), "");
    injector->scroll({.phase = phase_e::changed, .dy = -0.25});
    EXPECT_EQ(take(), "wheel -1");
    injector->scroll({.phase = phase_e::ended});
    injector->scroll({.momentum = phase_e::began, .dy = -5});
    injector->scroll({.momentum = phase_e::changed, .dy = -2});
    injector->scroll({.momentum = phase_e::ended});
    EXPECT_EQ(take(), "wheel -10 wheel -4");
  }

  TEST_F(WindowsTrackpadTest, ScrollsInWholeNotchesWhenAsked) {
    high_resolution = false;
    injector->scroll({.phase = phase_e::began, .dy = 25});
    injector->scroll({.phase = phase_e::changed, .dy = 25});
    EXPECT_EQ(take(), "");
    injector->scroll({.phase = phase_e::changed, .dy = 25});
    EXPECT_EQ(take(), "wheel 120");
    // What is left over does not carry into the next scroll.
    injector->scroll({.phase = phase_e::ended});
    injector->scroll({.phase = phase_e::began, .dy = 45});
    EXPECT_EQ(take(), "");
  }

  TEST_F(WindowsTrackpadTest, PinchHoldsCtrlUntilItEnds) {
    injector->magnify({phase_e::began, 0});
    injector->magnify({phase_e::changed, 0.001});
    EXPECT_EQ(take(), "") << "resting fingers press nothing";
    injector->magnify({phase_e::changed, 0.1});
    EXPECT_EQ(take(), "+ctrl wheel 120");
    injector->magnify({phase_e::changed, 0.05});
    EXPECT_EQ(take(), "wheel 60");
    // Fingers that pinch also move.
    injector->scroll({.phase = phase_e::began, .dy = 50});
    injector->scroll({.phase = phase_e::changed, .dy = 50});
    EXPECT_EQ(take(), "");
    injector->magnify({phase_e::changed, -0.5});
    EXPECT_EQ(take(), "wheel -870");
    injector->magnify({phase_e::ended, 0});
    EXPECT_EQ(take(), "-ctrl");
    injector->scroll({.phase = phase_e::changed, .dy = 50});
    EXPECT_EQ(take(), "wheel 100");
  }

  TEST_F(WindowsTrackpadTest, PinchSurvivesExtremeDeltas) {
    injector->magnify({phase_e::began, 0});
    injector->magnify({phase_e::changed, -5});
    injector->magnify({phase_e::cancelled, 0});
    EXPECT_EQ(take(), "+ctrl wheel -2880 -ctrl");
  }

  TEST_F(WindowsTrackpadTest, LeavesTheUsersCtrlAlone) {
    user_keys = {VK_CONTROL};
    injector->magnify({phase_e::began, 0.1});
    injector->magnify({phase_e::ended, 0});
    EXPECT_EQ(take(), "wheel 120");
  }

  TEST_F(WindowsTrackpadTest, DoesNotScrollWhenCtrlIsRefused) {
    refuse = true;
    injector->magnify({phase_e::began, 0.1});
    injector->magnify({phase_e::ended, 0});
    refuse = false;
    EXPECT_EQ(take(), "");
    EXPECT_TRUE(held.empty());
  }

  TEST_F(WindowsTrackpadTest, RetriesARefusedRelease) {
    injector->magnify({phase_e::began, 0.1});
    refuse = true;
    injector->magnify({phase_e::ended, 0});
    EXPECT_TRUE(held.contains(VK_CONTROL));
    refuse = false;
    injector->scroll({.phase = phase_e::began, .dy = 10});
    EXPECT_EQ(take(), "+ctrl wheel 120 -ctrl wheel 20");
    EXPECT_TRUE(held.empty());
  }

  TEST_F(WindowsTrackpadTest, ReleasesCtrlWhenTheClientGoesAway) {
    {
      trackpad::gesture_tracker_t tracker {injector, 500ms};
      tracker.handle(trackpad::magnify_t {phase_e::began, 0.1}, {});
      EXPECT_TRUE(held.contains(VK_CONTROL));
      // The channel closes.
    }
    EXPECT_TRUE(held.empty());
    trackpad::gesture_tracker_t tracker {injector, 500ms};
    tracker.handle(trackpad::magnify_t {phase_e::began, 0.1}, {});
    EXPECT_TRUE(held.contains(VK_CONTROL));
    // The client goes quiet.
    EXPECT_TRUE(tracker.expire(std::chrono::steady_clock::time_point {500ms}));
    EXPECT_TRUE(held.empty());
  }

  TEST_F(WindowsTrackpadTest, ReleasesCtrlWithTheInjector) {
    injector->magnify({phase_e::began, 0.1});
    EXPECT_TRUE(held.contains(VK_CONTROL));
    injector.reset();
    EXPECT_TRUE(held.empty());
  }

  TEST_F(WindowsTrackpadTest, SwipesPressShortcuts) {
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, 0.5), "+win +ctrl +left -left -ctrl -win");
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, -0.01), "+win +ctrl +right -right -ctrl -win");
    EXPECT_EQ(swipe(swipe_kind_e::vertical, 0.5), "+win +tab -tab -win");
    EXPECT_EQ(swipe(swipe_kind_e::vertical, -0.5), "+win +D -D -win");
    EXPECT_EQ(swipe(swipe_kind_e::pinch, 0.5), "+win +D -D -win");
    EXPECT_EQ(swipe(swipe_kind_e::pinch, -0.5), "+win -win");
    task_view = true;
    EXPECT_EQ(swipe(swipe_kind_e::vertical, 0.5), "");
    EXPECT_EQ(swipe(swipe_kind_e::vertical, -0.5), "+win +tab -tab -win");
  }

  TEST_F(WindowsTrackpadTest, SwipesThatAreCalledOffDoNothing) {
    injector->swipe({swipe_kind_e::horizontal, phase_e::began, 0, 0});
    injector->swipe({swipe_kind_e::horizontal, phase_e::changed, 0.9, 3});
    injector->swipe({swipe_kind_e::horizontal, phase_e::cancelled, 0.9, 0});
    EXPECT_EQ(take(), "");
    // Fingers that move back call it off too, as on macOS.
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, 0.5, -2), "");
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, 0.5, -0.1), "+win +ctrl +left -left -ctrl -win");
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, 0, 0), "");
  }

  TEST_F(WindowsTrackpadTest, SwipesRespectHeldKeys) {
    user_keys = {VK_SHIFT};
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, 1), "");
    user_keys = {VK_CONTROL};
    EXPECT_EQ(swipe(swipe_kind_e::vertical, 1), "");
    EXPECT_EQ(swipe(swipe_kind_e::horizontal, 1), "+win +left -left -win");
    user_keys = {VK_RWIN};
    EXPECT_EQ(swipe(swipe_kind_e::vertical, 1), "+tab -tab");
    EXPECT_EQ(swipe(swipe_kind_e::pinch, -1), "");
  }

  TEST_F(WindowsTrackpadTest, ReleasesAShortcutThatWasCutShort) {
    accept = 2;
    injector->swipe({swipe_kind_e::horizontal, phase_e::ended, 1, 0});
    EXPECT_EQ(take(), "+win +ctrl -left -ctrl -win");
    EXPECT_TRUE(held.empty());
  }

  /**
   * @brief Wheel messages that a window received.
   */
  struct wheel_log_t {
    int vertical = 0;  ///< Wheel units without Ctrl.
    int horizontal = 0;  ///< Horizontal wheel units.
    int zoom = 0;  ///< Wheel units with Ctrl held.

    /**
     * @brief Window procedure that writes wheel messages down.
     *
     * @param window Window.
     * @param message Message.
     * @param wparam First parameter.
     * @param lparam Second parameter.
     * @return Result of the message.
     */
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
      if (auto *log = reinterpret_cast<wheel_log_t *>(GetWindowLongPtrW(window, GWLP_USERDATA))) {
        const int units = GET_WHEEL_DELTA_WPARAM(wparam);
        if (message == WM_MOUSEWHEEL) {
          (GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL ? log->zoom : log->vertical) += units;
          return 0;
        }
        if (message == WM_MOUSEHWHEEL) {
          log->horizontal += units;
          return 0;
        }
      }
      return DefWindowProcW(window, message, wparam, lparam);
    }
  };

  // Moves the pointer and sends real input, so it runs only when SUNSHINE_TEST_INPUT is set, as it is in CI.
  TEST(WindowsTrackpadInputTest, ReachesAWindowWhenAsked) {
    if (!std::getenv("SUNSHINE_TEST_INPUT")) {
      GTEST_SKIP() << "SUNSHINE_TEST_INPUT is not set, sending no input";
    }
    wheel_log_t log;
    WNDCLASSEXW window_class {};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = &wheel_log_t::window_proc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = L"SunshineTrackpadTest";
    RegisterClassExW(&window_class);
    auto *window = CreateWindowExW(WS_EX_TOPMOST, window_class.lpszClassName, L"Trackpad test", WS_POPUP | WS_VISIBLE, 0, 0, 400, 400, nullptr, nullptr, window_class.hInstance, nullptr);
    ASSERT_NE(window, nullptr);
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&log));
    const auto pump = [](std::chrono::milliseconds time) {
      const auto end = std::chrono::steady_clock::now() + time;
      while (std::chrono::steady_clock::now() < end) {
        MSG message;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
          DispatchMessageW(&message);
        }
        std::this_thread::sleep_for(5ms);
      }
    };
    pump(200ms);
    // Windows activates a window of a background process only when the user clicks it.
    SetCursorPos(200, 200);
    std::array<INPUT, 2> click {};
    click[0].type = click[1].type = INPUT_MOUSE;
    click[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    click[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    ASSERT_EQ(SendInput(2, click.data(), sizeof(INPUT)), 2u);
    pump(300ms);
    SetForegroundWindow(window);
    SetFocus(window);
    pump(100ms);
    const auto class_of = [](HWND other) {
      std::array<char, 128> name {};
      GetClassNameA(other, name.data(), static_cast<int>(name.size()));
      return std::string {name.data()};
    };
    POINT pointer {};
    GetCursorPos(&pointer);
    if (WindowFromPoint(pointer) != window || GetForegroundWindow() != window) {
      const auto covered_by = class_of(WindowFromPoint(pointer));
      const auto foreground = class_of(GetForegroundWindow());
      DestroyWindow(window);
      GTEST_SKIP() << "another window receives the input: \"" << covered_by << "\" is under the pointer, \"" << foreground << "\" is in the foreground";
    }

    auto options = platf::trackpad_input::system_options();
    options.high_resolution = []() {
      return true;
    };
    {
      platf::trackpad_input::injector_t system {options};
      system.scroll({.phase = phase_e::began, .dx = 5, .dy = -30});
      pump(200ms);
      EXPECT_EQ(log.vertical, -60);
      EXPECT_EQ(log.horizontal, -10);
      EXPECT_EQ(log.zoom, 0);

      system.magnify({phase_e::began, 0.1});
      pump(200ms);
      EXPECT_EQ(log.zoom, 120);
      EXPECT_NE(GetAsyncKeyState(VK_CONTROL) & 0x8000, 0);
      system.magnify({phase_e::cancelled, 0});
      pump(200ms);
      EXPECT_EQ(GetAsyncKeyState(VK_CONTROL) & 0x8000, 0);
      EXPECT_EQ(log.vertical, -60);

      system.magnify({phase_e::began, 0.1});
      pump(100ms);
    }
    pump(200ms);
    EXPECT_EQ(GetAsyncKeyState(VK_CONTROL) & 0x8000, 0) << "the injector left Ctrl pressed";
    DestroyWindow(window);
  }
}  // namespace
#endif
