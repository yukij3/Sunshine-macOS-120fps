/**
 * @file src/trackpad.cpp
 * @brief Definitions for playing a paired client's trackpad gestures on the host.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <type_traits>
#include <utility>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

// local includes
#include "logging.h"
#include "nvhttp.h"
#include "trackpad.h"

using namespace std::literals;

namespace trackpad {
  namespace asio = boost::asio;
  using steady_clock = std::chrono::steady_clock;

  namespace {
    constexpr double SCROLL_UNIT = 1.0 / 256.0;  ///< Points per wire unit of a scroll distance.
    constexpr double FIXED_UNIT = 1.0 / 65536.0;  ///< Value of a wire unit of every other quantity.

    /**
     * @brief Append an unsigned integer in big-endian order.
     *
     * @param out Destination.
     * @param value Value.
     * @param size Bytes to write.
     */
    void put_be(std::string &out, std::uint64_t value, int size) {
      for (int shift = (size - 1) * 8; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
      }
    }

    /**
     * @brief Read a byte.
     *
     * @param body Frame body.
     * @param offset Offset of the byte; must be in range.
     * @return Value.
     */
    std::uint8_t get_u8(std::string_view body, std::size_t offset) {
      return static_cast<std::uint8_t>(body[offset]);
    }

    /**
     * @brief Read a big-endian signed 32-bit integer.
     *
     * @param body Frame body.
     * @param offset Offset of the first byte; all four must be in range.
     * @return Value.
     */
    std::int32_t get_i32(std::string_view body, std::size_t offset) {
      std::uint32_t value = 0;
      for (std::size_t i = 0; i < 4; ++i) {
        value = value << 8 | get_u8(body, offset + i);
      }
      return static_cast<std::int32_t>(value);
    }

    /**
     * @brief Decode a phase byte.
     *
     * @param value Wire value.
     * @param out Receives the phase.
     * @return False when the value is not a known phase.
     */
    bool get_phase(std::uint8_t value, phase_e &out) {
      out = static_cast<phase_e>(value);
      return out <= phase_e::may_begin;
    }
  }  // namespace

  std::string make_frame(frame_e type, std::string_view body) {
    return push_channel::make_frame(static_cast<std::uint8_t>(type), body);
  }

  std::string make_hello(std::uint32_t capabilities) {
    std::string body;
    put_be(body, PROTOCOL_VERSION, 2);
    put_be(body, capabilities, 4);
    return make_frame(frame_e::hello, body);
  }

  parse_e parse_gesture(std::uint8_t type, std::string_view body, gesture_t &out) {
    switch (static_cast<frame_e>(type)) {
      case frame_e::scroll:
        {
          if (body.size() < 10) {
            return parse_e::malformed;
          }
          scroll_t event;
          if (!get_phase(get_u8(body, 0), event.phase) || !get_phase(get_u8(body, 1), event.momentum)) {
            return parse_e::skipped;
          }
          // Momentum starts after the fingers were lifted, so an event never belongs to both.
          if (event.phase != phase_e::none && event.momentum != phase_e::none) {
            return parse_e::skipped;
          }
          event.dx = get_i32(body, 2) * SCROLL_UNIT;
          event.dy = get_i32(body, 6) * SCROLL_UNIT;
          out = event;
          return parse_e::ok;
        }
      case frame_e::magnify:
      case frame_e::rotate:
        {
          if (body.size() < 5) {
            return parse_e::malformed;
          }
          phase_e phase;
          if (!get_phase(get_u8(body, 0), phase)) {
            return parse_e::skipped;
          }
          const double delta = get_i32(body, 1) * FIXED_UNIT;
          if (static_cast<frame_e>(type) == frame_e::magnify) {
            out = magnify_t {phase, delta};
          } else {
            out = rotate_t {phase, delta};
          }
          return parse_e::ok;
        }
      case frame_e::smart_zoom:
        out = smart_zoom_t {};
        return parse_e::ok;
      case frame_e::swipe:
        {
          if (body.size() < 10) {
            return parse_e::malformed;
          }
          swipe_t event;
          event.kind = static_cast<swipe_kind_e>(get_u8(body, 0));
          if (event.kind < swipe_kind_e::horizontal || event.kind > swipe_kind_e::pinch || !get_phase(get_u8(body, 1), event.phase)) {
            return parse_e::skipped;
          }
          event.progress = get_i32(body, 2) * FIXED_UNIT;
          event.velocity = get_i32(body, 6) * FIXED_UNIT;
          out = event;
          return parse_e::ok;
        }
      default:
        return parse_e::skipped;
    }
  }

  bool released_moving_back(const swipe_t &event) {
    // In progress per second. Fingers held still report up to about 0.3, a flick 2 and more.
    constexpr double return_velocity = 0.5;
    return event.progress * event.velocity < 0 && std::abs(event.velocity) >= return_velocity;
  }

  std::int32_t point_accumulator_t::add(double delta, std::int32_t step) {
    if (delta * remainder < 0) {
      remainder = 0;
    }
    remainder += delta;
    const auto whole = std::trunc(remainder / step) * step;
    remainder -= whole;
    return static_cast<std::int32_t>(whole);
  }

  gesture_tracker_t::gesture_tracker_t(std::shared_ptr<injector_t> injector, std::chrono::milliseconds timeout):
      injector {std::move(injector)},
      timeout {timeout} {
  }

  gesture_tracker_t::~gesture_tracker_t() {
    cancel_all();
  }

  bool gesture_tracker_t::advance(std::optional<clock::time_point> &open, phase_e phase, clock::time_point now, void (gesture_tracker_t::*cancel)()) {
    switch (phase) {
      case phase_e::began:
        if (open) {
          (this->*cancel)();
        }
        open = now;
        return true;
      case phase_e::changed:
        if (open) {
          open = now;
          return true;
        }
        return false;
      case phase_e::ended:
      case phase_e::cancelled:
        return std::exchange(open, std::nullopt).has_value();
      case phase_e::none:
      case phase_e::may_begin:
        break;
    }
    return false;
  }

  void gesture_tracker_t::handle(const gesture_t &gesture, clock::time_point now) {
    const auto capabilities = injector->capabilities();
    std::visit([&](const auto &event) {
      using event_t = std::decay_t<decltype(event)>;
      if constexpr (std::is_same_v<event_t, scroll_t>) {
        if (capabilities & CAP_SCROLL) {
          on_scroll(event);
        }
      } else if constexpr (std::is_same_v<event_t, magnify_t>) {
        if ((capabilities & CAP_MAGNIFY) && advance(magnify_seen, event.phase, now, &gesture_tracker_t::cancel_magnify)) {
          injector->magnify(event);
        }
      } else if constexpr (std::is_same_v<event_t, rotate_t>) {
        if ((capabilities & CAP_ROTATE) && advance(rotate_seen, event.phase, now, &gesture_tracker_t::cancel_rotate)) {
          injector->rotate(event);
        }
      } else if constexpr (std::is_same_v<event_t, smart_zoom_t>) {
        if (capabilities & CAP_SMART_ZOOM) {
          injector->smart_zoom();
        }
      } else {
        // Steps of another kind than the open swipe belong to one that was never begun, or was replaced.
        const bool stray = event.phase != phase_e::began && event.kind != last_swipe.kind;
        if ((capabilities & CAP_SWIPE) && !stray && advance(swipe_seen, event.phase, now, &gesture_tracker_t::cancel_swipe)) {
          last_swipe = event;
          injector->swipe(event);
        }
      }
    },
               gesture);
  }

  void gesture_tracker_t::on_scroll(const scroll_t &event) {
    if (event.momentum != phase_e::none) {
      switch (event.momentum) {
        case phase_e::began:
          cancel_scroll();
          end_momentum();
          momentum_open = true;
          break;
        case phase_e::changed:
          if (!momentum_open) {
            return;
          }
          break;
        case phase_e::ended:
        case phase_e::cancelled:
          if (!std::exchange(momentum_open, false)) {
            return;
          }
          break;
        default:
          return;
      }
      injector->scroll(event);
      return;
    }

    switch (event.phase) {
      case phase_e::none:
        // A device without phases, such as a wheel that reports points.
        break;
      case phase_e::may_begin:
      case phase_e::began:
        // Fingers on the trackpad stop the momentum.
        end_momentum();
        if (scroll_open && !(scroll_resting && event.phase == phase_e::began)) {
          cancel_scroll();
        }
        scroll_open = true;
        scroll_resting = event.phase == phase_e::may_begin;
        break;
      case phase_e::changed:
        if (!scroll_open || scroll_resting) {
          return;
        }
        break;
      case phase_e::ended:
      case phase_e::cancelled:
        if (!std::exchange(scroll_open, false)) {
          return;
        }
        break;
    }
    injector->scroll(event);
  }

  bool gesture_tracker_t::cancel_scroll() {
    if (!std::exchange(scroll_open, false)) {
      return false;
    }
    injector->scroll({.phase = phase_e::cancelled});
    return true;
  }

  bool gesture_tracker_t::end_momentum() {
    if (!std::exchange(momentum_open, false)) {
      return false;
    }
    injector->scroll({.momentum = phase_e::ended});
    return true;
  }

  void gesture_tracker_t::cancel_magnify() {
    magnify_seen.reset();
    injector->magnify({.phase = phase_e::cancelled});
  }

  void gesture_tracker_t::cancel_rotate() {
    rotate_seen.reset();
    injector->rotate({.phase = phase_e::cancelled});
  }

  void gesture_tracker_t::cancel_swipe() {
    swipe_seen.reset();
    last_swipe.phase = phase_e::cancelled;
    last_swipe.velocity = 0;
    injector->swipe(last_swipe);
  }

  bool gesture_tracker_t::expire(clock::time_point now) {
    bool cancelled = false;
    auto check = [&](const std::optional<clock::time_point> &seen, void (gesture_tracker_t::*cancel)()) {
      if (seen && now - *seen >= timeout) {
        (this->*cancel)();
        cancelled = true;
      }
    };
    check(magnify_seen, &gesture_tracker_t::cancel_magnify);
    check(rotate_seen, &gesture_tracker_t::cancel_rotate);
    check(swipe_seen, &gesture_tracker_t::cancel_swipe);
    return cancelled;
  }

  std::optional<gesture_tracker_t::clock::time_point> gesture_tracker_t::deadline() const {
    std::optional<clock::time_point> first;
    for (const auto &seen : {magnify_seen, rotate_seen, swipe_seen}) {
      if (seen && (!first || *seen < *first)) {
        first = seen;
      }
    }
    if (first) {
      *first += timeout;
    }
    return first;
  }

  bool gesture_tracker_t::cancel_all() {
    bool open = cancel_scroll();
    open = end_momentum() || open;
    if (magnify_seen) {
      cancel_magnify();
      open = true;
    }
    if (rotate_seen) {
      cancel_rotate();
      open = true;
    }
    if (swipe_seen) {
      cancel_swipe();
      open = true;
    }
    return open;
  }

  /**
   * @brief A trackpad channel: an upgraded TLS connection of a paired client.
   *
   * All member functions run on the connection's executor (the nvhttp HTTPS thread).
   */
  class session_t: public std::enable_shared_from_this<session_t> {
  public:
    /**
     * @brief Wrap an authorized, upgraded connection.
     *
     * @param service Owning service.
     * @param injector Plays the gestures.
     * @param socket TLS stream.
     * @param cert_pem Client certificate.
     * @param name Paired client name.
     * @param peer Remote address for logs.
     * @param timing Ping, check and timeout intervals.
     */
    session_t(std::weak_ptr<service_t> service, std::shared_ptr<injector_t> injector, std::unique_ptr<nvhttp::SunshineHTTPS> socket, std::string cert_pem, std::string name, std::string peer, timing_t timing):
        service {std::move(service)},
        socket {std::move(socket)},
        timer {this->socket->get_executor()},
        gesture_timer {this->socket->get_executor()},
        cert_pem {std::move(cert_pem)},
        name {std::move(name)},
        peer {std::move(peer)},
        timing {timing},
        capabilities {injector->capabilities()},
        tracker {std::move(injector), timing.gesture_timeout} {
    }

    /**
     * @brief Close the socket without a TLS shutdown exchange. The tracker cancels what is still open.
     */
    ~session_t() {
      if (socket) {
        boost::system::error_code ec;
        socket->lowest_layer().close(ec);
      }
    }

    session_t(const session_t &) = delete;
    session_t &operator=(const session_t &) = delete;

    /**
     * @brief Send the upgrade response and the hello, and start reading frames.
     */
    void start() {
      auto now = steady_clock::now();
      last_rx = now;
      next_ping = now + timing.ping_interval;
      next_check = now + timing.check_interval;
      BOOST_LOG(info) << "trackpad: "sv << label() << " connected"sv;
      send(push_channel::switching_protocols(UPGRADE_PROTOCOL) + make_hello(capabilities));
      arm_tick();
      read_header();
    }

    /**
     * @brief Cancel the open gestures and close the channel.
     *
     * @param why Reason for logs.
     */
    void close(std::string_view why) {
      if (closed) {
        return;
      }
      closed = true;
      const bool open = tracker.cancel_all();
      BOOST_LOG(info) << "trackpad: "sv << label() << " disconnected: "sv << why << (open ? " (open gesture cancelled)"sv : ""sv);
      timer.cancel();
      gesture_timer.cancel();
      boost::system::error_code ec;
      socket->lowest_layer().shutdown(asio::ip::tcp::socket::shutdown_both, ec);
      socket->lowest_layer().close(ec);
      if (auto svc = service.lock()) {
        svc->remove_session(this);
      }
    }

    /**
     * @brief Executor of the connection.
     *
     * @return Executor to post work for this channel to.
     */
    asio::any_io_executor executor() {
      return socket->get_executor();
    }

    /**
     * @brief Certificate of the client.
     *
     * @return PEM text.
     */
    const std::string &cert() const {
      return cert_pem;
    }

    /**
     * @brief Client description for logs.
     *
     * @return Name and address.
     */
    std::string label() const {
      return (name.empty() ? "client"s : "\""s + name + "\""s) + " ("s + peer + ")"s;
    }

  private:
    /**
     * @brief Schedule the periodic liveness, ping and authorization check.
     */
    void arm_tick() {
      timer.expires_after(timing.tick);
      timer.async_wait([self = shared_from_this()](const boost::system::error_code &ec) {
        if (ec || self->closed) {
          return;
        }
        self->tick();
      });
    }

    /**
     * @brief Close the channel when the client went silent, was unpaired or stopped streaming; ping it otherwise.
     */
    void tick() {
      auto now = steady_clock::now();
      if (now - last_rx > timing.silence_timeout) {
        close("client silent for too long"sv);
        return;
      }
      if (now >= next_check) {
        next_check = now + timing.check_interval;
        auto svc = service.lock();
        if (!svc) {
          close("service stopped"sv);
          return;
        }
        switch (svc->check_access(cert_pem)) {
          case push_channel::access_e::allowed:
            break;
          case push_channel::access_e::disabled:
            close("trackpad gestures were turned off"sv);
            return;
          case push_channel::access_e::unauthorized:
            close("client is no longer paired or enabled"sv);
            return;
          case push_channel::access_e::not_streaming:
            close("stream ended"sv);
            return;
        }
      }
      if (now >= next_ping) {
        next_ping = now + timing.ping_interval;
        std::string body;
        put_be(body, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count()), 8);
        send(make_frame(frame_e::ping, body));
      }
      arm_tick();
    }

    /**
     * @brief Make sure the watchdog runs while a gesture is open.
     *
     * The timer is left alone when it is already pending: it fires at the deadline of an earlier frame, finds the
     * gesture alive and is armed again, so that steady input does not reset a timer with every frame.
     */
    void arm_watchdog() {
      if (watchdog_armed) {
        return;
      }
      const auto deadline = tracker.deadline();
      if (!deadline) {
        return;
      }
      watchdog_armed = true;
      gesture_timer.expires_at(*deadline);
      gesture_timer.async_wait([self = shared_from_this()](const boost::system::error_code &ec) {
        if (ec || self->closed) {
          return;
        }
        self->watchdog_armed = false;
        if (self->tracker.expire(steady_clock::now())) {
          BOOST_LOG(debug) << "trackpad: "sv << self->label() << " went quiet during a gesture, cancelled it"sv;
        }
        self->arm_watchdog();
      });
    }

    /**
     * @brief Read the next frame header.
     */
    void read_header() {
      asio::async_read(*socket, asio::buffer(header), [self = shared_from_this()](const boost::system::error_code &ec, std::size_t) {
        if (self->closed) {
          return;
        }
        if (ec) {
          self->close(ec == asio::error::eof || ec == asio::ssl::error::stream_truncated ? "closed by client"s : ec.message());
          return;
        }
        auto parsed = push_channel::parse_frame_header(std::string_view {self->header.data(), self->header.size()}, MAX_BODY_BYTES);
        if (!parsed) {
          self->close("invalid or oversized frame"sv);
          return;
        }
        self->read_body(parsed->type, parsed->body_size);
      });
    }

    /**
     * @brief Read a frame body.
     *
     * @param type Frame type.
     * @param size Body size.
     */
    void read_body(std::uint8_t type, std::size_t size) {
      body.resize(size);
      if (size == 0) {
        handle(type);
        return;
      }
      asio::async_read(*socket, asio::buffer(body), [self = shared_from_this(), type](const boost::system::error_code &ec, std::size_t) {
        if (self->closed) {
          return;
        }
        if (ec) {
          self->close(ec.message());
          return;
        }
        self->handle(type);
      });
    }

    /**
     * @brief Handle a complete frame and continue reading.
     *
     * @param type Frame type.
     */
    void handle(std::uint8_t type) {
      last_rx = steady_clock::now();
      if (type == static_cast<std::uint8_t>(frame_e::ping)) {
        send(make_frame(frame_e::pong, body));
      } else {
        gesture_t gesture;
        switch (parse_gesture(type, body, gesture)) {
          case parse_e::ok:
            tracker.handle(gesture, last_rx);
            arm_watchdog();
            break;
          case parse_e::malformed:
            close("malformed gesture frame"sv);
            return;
          case parse_e::skipped:
            // pong, hello and unknown types need no answer
            break;
        }
      }
      if (!closed) {
        read_header();
      }
    }

    /**
     * @brief Queue bytes for writing.
     *
     * @param data Bytes to write.
     */
    void send(std::string data) {
      if (closed) {
        return;
      }
      // A client that sends pings but never reads the pongs must not grow the queue without bound.
      if (queued_bytes + data.size() > MAX_QUEUED_BYTES) {
        close("client does not read"sv);
        return;
      }
      queued_bytes += data.size();
      queue.push_back(std::move(data));
      if (!writing) {
        write_next();
      }
    }

    /**
     * @brief Write the next queued buffer.
     */
    void write_next() {
      if (closed || queue.empty()) {
        writing = false;
        return;
      }
      writing = true;
      asio::async_write(*socket, asio::buffer(queue.front()), [self = shared_from_this()](const boost::system::error_code &ec, std::size_t) {
        if (self->closed) {
          return;
        }
        if (ec) {
          self->close("send: "s + ec.message());
          return;
        }
        self->queued_bytes -= self->queue.front().size();
        self->queue.pop_front();
        self->write_next();
      });
    }

    std::weak_ptr<service_t> service;  ///< Owning service.
    std::unique_ptr<nvhttp::SunshineHTTPS> socket;  ///< TLS stream.
    asio::steady_timer timer;  ///< Periodic tick.
    asio::steady_timer gesture_timer;  ///< Gesture watchdog.
    std::string cert_pem;  ///< Client certificate.
    std::string name;  ///< Paired client name.
    std::string peer;  ///< Remote address.
    timing_t timing;  ///< Intervals.
    std::uint32_t capabilities;  ///< Gestures offered to the client.
    gesture_tracker_t tracker;  ///< Keeps gesture sequences well formed.
    std::array<char, push_channel::FRAME_HEADER_SIZE> header {};  ///< Frame header being read.
    std::string body;  ///< Frame body being read; keeps its capacity between frames.
    std::deque<std::string> queue;  ///< Pending writes.
    std::size_t queued_bytes = 0;  ///< Bytes in queue.
    bool writing = false;  ///< A write is in flight.
    bool closed = false;  ///< close() was called.
    bool watchdog_armed = false;  ///< gesture_timer is pending.
    steady_clock::time_point last_rx;  ///< Time of the last complete frame.
    steady_clock::time_point next_ping;  ///< When to ping next.
    steady_clock::time_point next_check;  ///< When to re-check authorization next.
  };

  service_t::service_t(std::shared_ptr<injector_t> injector, push_channel::policy_t policy, timing_t timing):
      injector {std::move(injector)},
      policy {std::move(policy)},
      timing {timing} {
  }

  void service_t::stop() {
    std::vector<std::weak_ptr<session_t>> open;
    {
      std::lock_guard lg {mutex};
      stopping = true;
      open.swap(sessions);
    }
    for (auto &weak : open) {
      if (auto session = weak.lock()) {
        asio::post(session->executor(), [session]() {
          session->close("host is shutting down"sv);
        });
      }
    }
  }

  push_channel::access_e service_t::check_access(const std::string &cert_pem, std::string *client_name) const {
    return push_channel::check_access(policy, supported(), cert_pem, client_name);
  }

  void service_t::accept_upgrade(std::unique_ptr<nvhttp::SunshineHTTPS> &socket, const std::string &path, const std::string &upgrade) {
    using push_channel::reject;
    auto sock = std::move(socket);
    auto peer = push_channel::remote_address(*sock);

    if (path != RESOURCE_PATH) {
      reject(std::move(sock), 404, "not found"sv);
      return;
    }
    if (!boost::iequals(upgrade, UPGRADE_PROTOCOL)) {
      reject(std::move(sock), 400, "unsupported upgrade protocol; expected "s + std::string {UPGRADE_PROTOCOL});
      return;
    }
    auto cert_pem = push_channel::peer_certificate_pem(sock->native_handle());
    if (cert_pem.empty()) {
      reject(std::move(sock), 401, "client certificate required"sv);
      return;
    }
    std::string name;
    switch (check_access(cert_pem, &name)) {
      case push_channel::access_e::allowed:
        break;
      case push_channel::access_e::disabled:
        BOOST_LOG(debug) << "trackpad: rejected "sv << peer << ": trackpad gestures are disabled or unsupported"sv;
        reject(std::move(sock), 403, supported() ? "trackpad gestures are disabled on this host"sv : "trackpad gestures are not supported on this host"sv);
        return;
      case push_channel::access_e::unauthorized:
        BOOST_LOG(info) << "trackpad: rejected "sv << peer << ": not a paired client"sv;
        reject(std::move(sock), 401, "client is not paired"sv);
        return;
      case push_channel::access_e::not_streaming:
        BOOST_LOG(debug) << "trackpad: rejected \""sv << name << "\" ("sv << peer << "): not streaming"sv;
        reject(std::move(sock), 409, "client is not streaming"sv);
        return;
    }

    boost::system::error_code ec;
    sock->lowest_layer().set_option(asio::ip::tcp::no_delay(true), ec);
    auto session = std::make_shared<session_t>(weak_from_this(), injector, std::move(sock), std::move(cert_pem), std::move(name), std::move(peer), timing);
    if (!add_session(session)) {
      // The service is shutting down; dropping the session closes the connection.
      return;
    }
    session->start();
  }

  bool service_t::add_session(const std::shared_ptr<session_t> &session) {
    std::vector<std::shared_ptr<session_t>> replaced;
    {
      std::lock_guard lg {mutex};
      if (stopping) {
        return false;
      }
      std::erase_if(sessions, [&](const std::weak_ptr<session_t> &weak) {
        auto other = weak.lock();
        if (other && other->cert() != session->cert()) {
          return false;
        }
        if (other) {
          replaced.push_back(std::move(other));
        }
        return true;
      });
      sessions.push_back(session);
    }
    // Same thread as the new channel, so the old one's gestures are cancelled before the new one starts any.
    for (auto &old : replaced) {
      old->close("replaced by a new connection from the same client"sv);
    }
    return true;
  }

  void service_t::remove_session(const session_t *session) {
    std::lock_guard lg {mutex};
    std::erase_if(sessions, [session](const std::weak_ptr<session_t> &weak) {
      auto other = weak.lock();
      return !other || other.get() == session;
    });
  }

  std::size_t service_t::session_count() const {
    std::lock_guard lg {mutex};
    return static_cast<std::size_t>(std::ranges::count_if(sessions, [](const auto &weak) {
      return !weak.expired();
    }));
  }
}  // namespace trackpad
