/**
 * @file src/trackpad.h
 * @brief Declarations for playing a paired client's trackpad gestures on the host.
 *
 * A paired client opens a channel on the GameStream HTTPS port with `GET /actions/trackpad` and
 * `Upgrade: sunshine-trackpad/1`, using the same client-certificate authorization and stream check as the clipboard
 * channel. After `101 Switching Protocols` the host says which gestures it can play and the client sends them as they
 * happen. See docs/trackpad.md for the wire format.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// local includes
#include "push_channel.h"

namespace trackpad {
  constexpr std::string_view UPGRADE_PROTOCOL = "sunshine-trackpad/1";  ///< Value of the HTTP Upgrade header for the channel.
  constexpr std::string_view RESOURCE_PATH = "/actions/trackpad";  ///< Path of the trackpad resource on the GameStream HTTPS port.
  constexpr std::size_t MAX_BODY_BYTES = 1024;  ///< Largest frame body; a larger frame closes the connection.
  constexpr std::size_t MAX_QUEUED_BYTES = 64u << 10;  ///< Unsent bytes above which a channel is closed (a client that does not read).
  constexpr std::uint16_t PROTOCOL_VERSION = 1;  ///< Version announced in the hello frame.

  /**
   * @brief Frame types of the trackpad channel.
   */
  enum class frame_e : std::uint8_t {
    hello = 1,  ///< Host to client, sent first: u16 version, u32 capabilities.
    scroll = 2,  ///< Client to host: u8 phase, u8 momentum phase, i32 dx, i32 dy in 1/256 point.
    magnify = 3,  ///< Client to host: u8 phase, i32 delta in 1/65536.
    rotate = 4,  ///< Client to host: u8 phase, i32 delta in 1/65536 degree.
    smart_zoom = 5,  ///< Client to host, empty.
    swipe = 6,  ///< Client to host: u8 kind, u8 phase, i32 progress in 1/65536, i32 velocity in 1/65536 per second.
    ping = 7,  ///< Either direction: any body, answered with a pong carrying the same body.
    pong = 8,  ///< Answer to a ping.
  };

  /**
   * @brief Capability bits announced in the hello frame.
   */
  enum capability_e : std::uint32_t {
    CAP_SCROLL = 1u << 0,  ///< Phased continuous scroll with momentum.
    CAP_MAGNIFY = 1u << 1,  ///< Pinch to zoom.
    CAP_ROTATE = 1u << 2,  ///< Two-finger rotation.
    CAP_SMART_ZOOM = 1u << 3,  ///< Two-finger double tap.
    CAP_SWIPE = 1u << 4,  ///< Multi-finger system swipes.
  };

  /**
   * @brief Phase of a gesture, as sent on the wire.
   */
  enum class phase_e : std::uint8_t {
    none = 0,  ///< Not part of a gesture.
    began = 1,  ///< First event of the gesture.
    changed = 2,  ///< The gesture moved, or its fingers are held still.
    ended = 3,  ///< The fingers were lifted.
    cancelled = 4,  ///< The gesture was abandoned.
    may_begin = 5,  ///< Fingers rest on the trackpad and have not moved yet.
  };

  /**
   * @brief Kind of a system swipe, as sent on the wire.
   */
  enum class swipe_kind_e : std::uint8_t {
    horizontal = 1,  ///< Switch between Spaces.
    vertical = 2,  ///< Mission Control and App Expose.
    pinch = 3,  ///< Launchpad and show desktop.
  };

  /**
   * @brief One scroll step.
   */
  struct scroll_t {
    phase_e phase = phase_e::none;  ///< Phase of the finger gesture.
    phase_e momentum = phase_e::none;  ///< Phase of the momentum that follows it.
    double dx = 0;  ///< Horizontal distance in points.
    double dy = 0;  ///< Vertical distance in points.
  };

  /**
   * @brief One step of a pinch.
   */
  struct magnify_t {
    phase_e phase = phase_e::none;  ///< Gesture phase.
    double delta = 0;  ///< Change of the scale factor.
  };

  /**
   * @brief One step of a rotation.
   */
  struct rotate_t {
    phase_e phase = phase_e::none;  ///< Gesture phase.
    double delta = 0;  ///< Change of the angle in degrees.
  };

  /**
   * @brief A two-finger double tap.
   */
  struct smart_zoom_t {};

  /**
   * @brief One step of a system swipe.
   */
  struct swipe_t {
    swipe_kind_e kind = swipe_kind_e::horizontal;  ///< Which swipe.
    phase_e phase = phase_e::none;  ///< Gesture phase.
    double progress = 0;  ///< Distance since the gesture began; positive to the right, up and for spreading fingers.
    double velocity = 0;  ///< Progress per second.
  };

  /**
   * @brief Whether the fingers were moving back when they were lifted, which calls a swipe off.
   *
   * @param event Step that ends a swipe.
   * @return True when the swipe must not take effect although it ended.
   */
  bool released_moving_back(const swipe_t &event);

  using gesture_t = std::variant<scroll_t, magnify_t, rotate_t, smart_zoom_t, swipe_t>;  ///< Any decoded gesture frame.

  /**
   * @brief Outcome of decoding a frame.
   */
  enum class parse_e {
    ok,  ///< The frame is a gesture.
    skipped,  ///< Not a gesture, or it uses a phase or swipe kind this host does not know.
    malformed,  ///< The body is shorter than its type requires.
  };

  /**
   * @brief Build a complete frame.
   *
   * @param type Frame type.
   * @param body Frame body.
   * @return Header followed by the body.
   */
  std::string make_frame(frame_e type, std::string_view body = {});

  /**
   * @brief Build the hello frame.
   *
   * @param capabilities Capability bits the host offers.
   * @return Complete frame.
   */
  std::string make_hello(std::uint32_t capabilities);

  /**
   * @brief Decode a gesture frame. Bytes after the known body are ignored.
   *
   * @param type Raw frame type.
   * @param body Frame body.
   * @param out Receives the gesture when the result is parse_e::ok.
   * @return What the frame is.
   */
  parse_e parse_gesture(std::uint8_t type, std::string_view body, gesture_t &out);

  /**
   * @brief Turns fractional distances into whole units and carries what is left over to the next event.
   */
  class point_accumulator_t {
  public:
    /**
     * @brief Add a distance. A change of direction drops the remainder.
     *
     * @param delta Distance in units, such as points.
     * @param step The result is a multiple of this.
     * @return Whole units to play now.
     */
    std::int32_t add(double delta, std::int32_t step = 1);

    /**
     * @brief Forget the remainder.
     */
    void reset() {
      remainder = 0;
    }

  private:
    double remainder = 0;  ///< Distance not played yet, less than one step.
  };

  /**
   * @brief Plays gestures on the host. Calls come from one thread at a time.
   */
  class injector_t {
  public:
    virtual ~injector_t() = default;

    /**
     * @brief Gestures this host can play.
     *
     * @return Capability bits.
     */
    virtual std::uint32_t capabilities() const = 0;

    /**
     * @brief Play one scroll step.
     *
     * @param event Scroll step; at most one of its phases is set.
     */
    virtual void scroll(const scroll_t &event) = 0;

    /**
     * @brief Play one step of a pinch.
     *
     * @param event Pinch step.
     */
    virtual void magnify(const magnify_t &event) = 0;

    /**
     * @brief Play one step of a rotation.
     *
     * @param event Rotation step.
     */
    virtual void rotate(const rotate_t &event) = 0;

    /**
     * @brief Play a two-finger double tap.
     */
    virtual void smart_zoom() = 0;

    /**
     * @brief Play one step of a system swipe.
     *
     * @param event Swipe step.
     */
    virtual void swipe(const swipe_t &event) = 0;
  };

  /**
   * @brief Passes gestures on to an injector as well-formed sequences and never leaves one open.
   *
   * Every sequence that reaches the injector starts with began (or may begin, for a scroll) and finishes with ended or
   * cancelled, whatever the client sends. Steps of a gesture that is not open, such as those that arrive after the
   * watchdog cancelled it, are dropped until the next began.
   */
  class gesture_tracker_t {
  public:
    using clock = std::chrono::steady_clock;  ///< Clock of the watchdog.

    /**
     * @brief Create a tracker.
     *
     * @param injector Receives the gestures.
     * @param timeout How long a pinch, rotation or swipe may go without a frame.
     */
    gesture_tracker_t(std::shared_ptr<injector_t> injector, std::chrono::milliseconds timeout);

    /**
     * @brief Cancel what is still open.
     */
    ~gesture_tracker_t();

    gesture_tracker_t(const gesture_tracker_t &) = delete;
    gesture_tracker_t &operator=(const gesture_tracker_t &) = delete;

    /**
     * @brief Play one gesture step. Gestures the injector does not offer are dropped.
     *
     * @param gesture Decoded frame.
     * @param now Arrival time.
     */
    void handle(const gesture_t &gesture, clock::time_point now);

    /**
     * @brief Cancel the gestures whose client went quiet.
     *
     * @param now Current time.
     * @return True when something was cancelled.
     */
    bool expire(clock::time_point now);

    /**
     * @brief When expire() has something to do next.
     *
     * @return Deadline of the gesture that has been quiet the longest, or nothing when none is open.
     */
    std::optional<clock::time_point> deadline() const;

    /**
     * @brief Cancel every open gesture.
     *
     * @return True when something was open.
     */
    bool cancel_all();

  private:
    /**
     * @brief Play one scroll step.
     *
     * @param event Scroll step.
     */
    void on_scroll(const scroll_t &event);

    /**
     * @brief Cancel an open finger scroll.
     *
     * @return True when one was open.
     */
    bool cancel_scroll();

    /**
     * @brief End an open momentum scroll.
     *
     * @return True when one was open.
     */
    bool end_momentum();

    /**
     * @brief Cancel an open pinch.
     */
    void cancel_magnify();

    /**
     * @brief Cancel an open rotation.
     */
    void cancel_rotate();

    /**
     * @brief Cancel an open swipe.
     */
    void cancel_swipe();

    /**
     * @brief Advance the state of a pinch, rotation or swipe.
     *
     * @param open Time of the gesture's last frame; empty when it is not open.
     * @param phase Phase of the new frame.
     * @param now Arrival time.
     * @param cancel Cancels the gesture that is still open when a new one begins.
     * @return True when the frame belongs to an open gesture and should be played.
     */
    bool advance(std::optional<clock::time_point> &open, phase_e phase, clock::time_point now, void (gesture_tracker_t::*cancel)());

    std::shared_ptr<injector_t> injector;  ///< Receives the gestures.
    std::chrono::milliseconds timeout;  ///< Quiet time after which a gesture is cancelled.
    bool scroll_open = false;  ///< A finger scroll began, or may begin.
    bool scroll_resting = false;  ///< The open finger scroll has not moved yet (may begin).
    bool momentum_open = false;  ///< A momentum scroll began.
    std::optional<clock::time_point> magnify_seen;  ///< Last frame of the open pinch.
    std::optional<clock::time_point> rotate_seen;  ///< Last frame of the open rotation.
    std::optional<clock::time_point> swipe_seen;  ///< Last frame of the open swipe; fingers make one swipe at a time.
    swipe_t last_swipe;  ///< Last step of the open swipe; its cancellation repeats the kind and progress.
  };

  /**
   * @brief Timing of the trackpad service. Tests shorten these.
   */
  struct timing_t {
    std::chrono::milliseconds tick {1000};  ///< How often each channel checks for silence and whether a ping is due.
    std::chrono::milliseconds ping_interval {15000};  ///< How often the host pings the client.
    std::chrono::milliseconds check_interval {1000};  ///< How often each channel re-checks its authorization and stream.
    std::chrono::milliseconds silence_timeout {45000};  ///< A channel that receives nothing for this long is closed.
    std::chrono::milliseconds gesture_timeout {500};  ///< A pinch, rotation or swipe without a frame for this long is cancelled.
  };

  class session_t;

  /**
   * @brief Trackpad service: one platform injector, one channel per client certificate.
   *
   * Everything runs on the connection's executor (the nvhttp HTTPS thread), so the service needs no thread of its own
   * and costs nothing while no client is connected.
   */
  class service_t: public std::enable_shared_from_this<service_t> {
  public:
    /**
     * @brief Create the service.
     *
     * @param injector Platform injector, or nullptr when the platform has none.
     * @param policy Access policy.
     * @param timing Intervals.
     */
    service_t(std::shared_ptr<injector_t> injector, push_channel::policy_t policy, timing_t timing = {});

    service_t(const service_t &) = delete;
    service_t &operator=(const service_t &) = delete;

    /**
     * @brief Refuse new channels and close the open ones. Call before the owning io_context is destroyed.
     *
     * A channel that cannot run any more because its io_context stopped cancels its gestures when it is destroyed.
     */
    void stop();

    /**
     * @brief Decide whether a client may use the trackpad channel.
     *
     * @param cert_pem Client certificate in PEM form.
     * @param client_name Receives the paired client's name when it is authorized.
     * @return Access decision.
     */
    push_channel::access_e check_access(const std::string &cert_pem, std::string *client_name = nullptr) const;

    /**
     * @brief Take over a connection whose request asked to upgrade to the trackpad channel.
     *
     * Answers `101 Switching Protocols` and starts the channel, or writes an HTTP error and closes.
     *
     * @param socket TLS stream of the connection; ownership is taken.
     * @param path Request path.
     * @param upgrade Value of the request's Upgrade header.
     */
    void accept_upgrade(std::unique_ptr<nvhttp::SunshineHTTPS> &socket, const std::string &path, const std::string &upgrade);

    /**
     * @brief Whether the platform has an injector.
     *
     * @return True when trackpad gestures can work here.
     */
    bool supported() const {
      return injector != nullptr;
    }

    /**
     * @brief Number of open channels.
     *
     * @return Channel count.
     */
    std::size_t session_count() const;

  private:
    friend class session_t;

    /**
     * @brief Register an authenticated channel, replacing the previous one of the same client.
     *
     * @param session Channel to add.
     * @return False when the service is stopping.
     */
    bool add_session(const std::shared_ptr<session_t> &session);

    /**
     * @brief Unregister a closed channel.
     *
     * @param session Channel to remove.
     */
    void remove_session(const session_t *session);

    std::shared_ptr<injector_t> injector;  ///< Platform injector, or nullptr. Shared with the channels.
    push_channel::policy_t policy;  ///< Access policy.
    timing_t timing;  ///< Intervals.

    mutable std::mutex mutex;  ///< Guards everything below.
    std::vector<std::weak_ptr<session_t>> sessions;  ///< Open channels.
    bool stopping = false;  ///< stop() was called.
  };
}  // namespace trackpad
