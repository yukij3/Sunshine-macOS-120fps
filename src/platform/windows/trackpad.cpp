/**
 * @file src/platform/windows/trackpad.cpp
 * @brief Definitions for playing trackpad gestures as Windows mouse wheel and keyboard input.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string_view>
#include <utility>

// local includes
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "trackpad.h"

using namespace std::literals;

namespace platf::trackpad_input {
  namespace {
    /**
     * @brief Create a wheel event.
     *
     * @param flag MOUSEEVENTF_WHEEL or MOUSEEVENTF_HWHEEL.
     * @param units Distance in wheel units; positive is up or right.
     * @return Input event.
     */
    INPUT wheel_event(DWORD flag, std::int32_t units) {
      INPUT input {};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = flag;
      input.mi.mouseData = static_cast<DWORD>(units);
      return input;
    }

    /**
     * @brief Create a key event.
     *
     * @param key Virtual key.
     * @param release True to release the key.
     * @return Input event.
     */
    INPUT key_event(WORD key, bool release) {
      INPUT input {};
      input.type = INPUT_KEYBOARD;
      input.ki.wVk = key;
      input.ki.wScan = static_cast<WORD>(MapVirtualKeyW(key, MAPVK_VK_TO_VSC));
      if (key == VK_LWIN || key == VK_LEFT || key == VK_RIGHT) {
        input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
      }
      if (release) {
        input.ki.dwFlags |= KEYEVENTF_KEYUP;
      }
      return input;
    }

    /**
     * @brief Insert input events into the system's input queue.
     *
     * @param events Events; nothing else is inserted between them.
     * @return Number of inserted events.
     */
    UINT send_input(std::span<INPUT> events) {
      const auto send = [&events]() {
        return SendInput(static_cast<UINT>(events.size()), events.data(), sizeof(INPUT));
      };
      auto inserted = send();
      // Fails when the input goes to another desktop than this thread's, such as the lock screen.
      if (inserted == 0 && syncThreadDesktop()) {
        inserted = send();
      }
      return inserted;
    }

    /**
     * @brief Look for Task View in the foreground.
     *
     * @return True when its window is the foreground window.
     */
    bool is_task_view_open() {
      std::array<wchar_t, 64> name {};
      if (!GetClassNameW(GetForegroundWindow(), name.data(), static_cast<int>(name.size()))) {
        return false;
      }
      // Windows 11, then Windows 10.
      return name.data() == L"XamlExplorerHostIslandWindow"sv || name.data() == L"MultitaskingViewFrame"sv;
    }
  }  // namespace

  options_t system_options() {
    options_t options;
    options.send = send_input;
    options.key_down = [](int key) {
      return (GetAsyncKeyState(key) & 0x8000) != 0;
    };
    options.task_view_open = is_task_view_open;
    options.keyboard_allowed = []() {
      return config::input.keyboard;
    };
    options.high_resolution = []() {
      return config::input.high_resolution_scrolling;
    };
    return options;
  }

  injector_t::injector_t(options_t options):
      options {std::move(options)} {
  }

  injector_t::~injector_t() {
    release_ctrl();
  }

  std::uint32_t injector_t::capabilities() const {
    return CAP_SCROLL | CAP_MAGNIFY | (options.keyboard_allowed() ? CAP_SWIPE : 0);
  }

  void injector_t::scroll(const scroll_t &event) {
    if (event.phase == phase_e::began || event.momentum == phase_e::began) {
      scroll_x.reset();
      scroll_y.reset();
    }
    // Fingers that pinch also move a little. With Ctrl held, that would zoom too.
    if (ctrl_held) {
      if (zooming) {
        return;
      }
      release_ctrl();
    }
    const std::int32_t step = options.high_resolution() ? 1 : WHEEL_DELTA;
    std::array<INPUT, 2> events;
    std::size_t count = 0;
    if (const auto up = scroll_y.add(event.dy * WHEEL_UNITS_PER_POINT, step)) {
      events[count++] = wheel_event(MOUSEEVENTF_WHEEL, up);
    }
    // Content that moves to the right shows what is on the left.
    if (const auto right = scroll_x.add(-event.dx * WHEEL_UNITS_PER_POINT, step)) {
      events[count++] = wheel_event(MOUSEEVENTF_HWHEEL, right);
    }
    if (count > 0) {
      options.send(std::span {events}.first(count));
    }
  }

  void injector_t::magnify(const magnify_t &event) {
    if (event.phase == phase_e::began) {
      zoom.reset();
      zooming = false;
    }
    // The delta changes the scale by a factor of 1 + delta, and every notch multiplies the scale.
    const double notches = std::log(std::max(1 + event.delta, 0.1)) / std::log(ZOOM_PER_NOTCH);
    if (const auto units = zoom.add(notches * WHEEL_DELTA, options.high_resolution() ? ZOOM_STEP : WHEEL_DELTA)) {
      zooming = true;
      hold_ctrl();
      auto wheel = wheel_event(MOUSEEVENTF_WHEEL, units);
      // Without Ctrl, the page would scroll instead.
      if (ctrl_held || options.key_down(VK_CONTROL)) {
        options.send({&wheel, 1});
      }
    }
    if (event.phase == phase_e::ended || event.phase == phase_e::cancelled) {
      zooming = false;
      release_ctrl();
    }
  }

  void injector_t::rotate([[maybe_unused]] const rotate_t &event) {
    // Not offered: Windows apps have no common input for it.
  }

  void injector_t::smart_zoom() {
    // Not offered: Windows apps have no common input for it.
  }

  void injector_t::swipe(const swipe_t &event) {
    if (event.phase != phase_e::ended || released_moving_back(event)) {
      return;
    }
    const auto direction = event.progress != 0 ? event.progress : event.velocity;
    if (direction == 0) {
      return;
    }
    release_ctrl();
    switch (event.kind) {
      case swipe_kind_e::horizontal:
        // Fingers moving right pull in the desktop on the left.
        press_shortcut({VK_LWIN, VK_CONTROL}, direction > 0 ? VK_LEFT : VK_RIGHT);
        break;
      case swipe_kind_e::vertical:
        {
          // Win+Tab opens and closes Task View.
          const bool open = options.task_view_open();
          if (open != (direction > 0)) {
            press_shortcut({VK_LWIN}, VK_TAB);
          } else if (!open) {
            press_shortcut({VK_LWIN}, 'D');
          }
          break;
        }
      case swipe_kind_e::pinch:
        if (direction > 0) {
          press_shortcut({VK_LWIN}, 'D');
        } else {
          press_shortcut({VK_LWIN}, 0);
        }
        break;
    }
  }

  void injector_t::press_shortcut(std::initializer_list<WORD> modifiers, WORD key) {
    const auto wanted = [&modifiers](WORD modifier) {
      return std::ranges::find(modifiers, modifier) != modifiers.end();
    };
    for (const WORD other : {VK_SHIFT, VK_MENU, VK_CONTROL}) {
      if (!wanted(other) && options.key_down(other)) {
        BOOST_LOG(debug) << "trackpad: swipe ignored while a modifier key is held"sv;
        return;
      }
    }
    std::vector<WORD> pressed;
    for (const auto modifier : modifiers) {
      const bool held = options.key_down(modifier) || (modifier == VK_LWIN && options.key_down(VK_RWIN));
      if (!held) {
        pressed.push_back(modifier);
      }
    }
    if (key) {
      pressed.push_back(key);
    }
    std::vector<INPUT> events;
    for (const auto code : pressed) {
      events.push_back(key_event(code, false));
    }
    for (auto code = pressed.rbegin(); code != pressed.rend(); ++code) {
      events.push_back(key_event(*code, true));
    }
    if (events.empty()) {
      return;
    }
    const auto inserted = options.send(events);
    if (inserted < events.size()) {
      BOOST_LOG(warning) << "trackpad: Windows did not accept the shortcut of a swipe"sv;
      if (inserted > 0) {
        // Releasing a key that is up does nothing.
        auto releases = std::span {events}.subspan(pressed.size());
        options.send(releases);
      }
    }
  }

  void injector_t::hold_ctrl() {
    if (ctrl_held || options.key_down(VK_CONTROL)) {
      return;
    }
    auto press = key_event(VK_CONTROL, false);
    ctrl_held = options.send({&press, 1}) == 1;
  }

  void injector_t::release_ctrl() {
    if (!ctrl_held) {
      return;
    }
    auto release = key_event(VK_CONTROL, true);
    if (options.send({&release, 1}) == 1) {
      ctrl_held = false;
    } else {
      BOOST_LOG(warning) << "trackpad: Windows did not accept the release of Ctrl"sv;
    }
  }
}  // namespace platf::trackpad_input

namespace platf {
  std::unique_ptr<trackpad::injector_t> make_trackpad_injector() {
    return std::make_unique<trackpad_input::injector_t>();
  }
}  // namespace platf
