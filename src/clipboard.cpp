/**
 * @file src/clipboard.cpp
 * @brief Definitions for clipboard sharing with paired clients.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cstdio>
#include <future>
#include <random>
#include <unordered_map>
#include <utility>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

// local includes
#include "clipboard.h"
#include "logging.h"
#include "nvhttp.h"
#include "platform/common.h"

using namespace std::literals;

namespace clipboard {
  namespace asio = boost::asio;
  using steady_clock = std::chrono::steady_clock;

  namespace {
    /**
     * @brief Append a big-endian integer.
     *
     * @tparam T Unsigned integer type.
     * @param out Buffer to append to.
     * @param value Value to write.
     */
    template<class T>
    void put_be(std::string &out, T value) {
      for (int shift = (int) (sizeof(T) * 8) - 8; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
      }
    }

    /**
     * @brief Bounds-checked big-endian reader over a byte view.
     */
    struct reader_t {
      std::string_view data;  ///< Remaining input.

      /**
       * @brief Read an unsigned big-endian integer.
       *
       * @tparam T Unsigned integer type.
       * @return The value, or nothing when the input is too short.
       */
      template<class T>
      std::optional<T> get() {
        if (data.size() < sizeof(T)) {
          return std::nullopt;
        }
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i) {
          value = static_cast<T>((value << 8) | static_cast<std::uint8_t>(data[i]));
        }
        data.remove_prefix(sizeof(T));
        return value;
      }

      /**
       * @brief Read raw bytes.
       *
       * @param size Byte count.
       * @return The bytes, or nothing when the input is too short.
       */
      std::optional<std::string_view> bytes(std::size_t size) {
        if (data.size() < size) {
          return std::nullopt;
        }
        auto out = data.substr(0, size);
        data.remove_prefix(size);
        return out;
      }
    };

    /**
     * @brief Milliseconds between two time points, for logs.
     *
     * @param from Start.
     * @param to End.
     * @return Elapsed milliseconds.
     */
    double elapsed_ms(steady_clock::time_point from, steady_clock::time_point to = steady_clock::now()) {
      return std::chrono::duration<double, std::milli>(to - from).count();
    }

    /**
     * @brief Format milliseconds with one decimal for logs.
     *
     * @param ms Milliseconds.
     * @return Text such as "3.4 ms".
     */
    std::string format_ms(double ms) {
      std::array<char, 32> buf {};
      std::snprintf(buf.data(), buf.size(), "%.1f ms", ms);
      return buf.data();
    }

  }  // namespace

  std::size_t clip_t::total_bytes() const {
    std::size_t total = 0;
    for (const auto &item : items) {
      total += item.data.size();
    }
    return total;
  }

  crypto::sha256_t clip_t::hash() const {
    std::string buf;
    buf.reserve(total_bytes() + items.size() * 5);
    for (const auto &item : items) {
      buf.push_back(static_cast<char>(item.format));
      put_be<std::uint32_t>(buf, static_cast<std::uint32_t>(item.data.size()));
      buf += item.data;
    }
    return crypto::hash(buf);
  }

  const std::string *clip_t::get(format_e format) const {
    auto it = std::ranges::find(items, format, &item_t::format);
    return it == items.end() ? nullptr : &it->data;
  }

  void clip_t::set(format_e format, std::string data) {
    auto it = std::ranges::lower_bound(items, format, std::less<>(), &item_t::format);
    if (it != items.end() && it->format == format) {
      it->data = std::move(data);
    } else {
      items.insert(it, item_t {format, std::move(data)});
    }
  }

  std::string clip_t::summary() const {
    std::string out;
    for (const auto &item : items) {
      if (!out.empty()) {
        out += ", ";
      }
      out += format_name(item.format);
      out += ' ';
      out += format_bytes(item.data.size());
    }
    if (concealed) {
      out += " [concealed]";
    }
    return out;
  }

  std::string_view format_name(format_e format) {
    switch (format) {
      case format_e::text:
        return "text"sv;
      case format_e::png:
        return "png"sv;
      case format_e::html:
        return "html"sv;
      case format_e::rtf:
        return "rtf"sv;
    }
    return "unknown"sv;
  }

  std::string format_bytes(std::size_t bytes) {
    std::array<char, 32> buf {};
    if (bytes < 1024) {
      std::snprintf(buf.data(), buf.size(), "%zu B", bytes);
    } else if (bytes < (1u << 20)) {
      std::snprintf(buf.data(), buf.size(), "%.1f KB", (double) bytes / 1024.0);
    } else {
      std::snprintf(buf.data(), buf.size(), "%.1f MB", (double) bytes / 1048576.0);
    }
    return buf.data();
  }

  std::string encode_clip(const clip_t &clip) {
    std::string out;
    out.reserve(10 + clip.total_bytes() + clip.items.size() * 5);
    put_be<std::uint64_t>(out, clip.id);
    out.push_back(clip.concealed ? 1 : 0);
    out.push_back(static_cast<char>(clip.items.size()));
    for (const auto &item : clip.items) {
      out.push_back(static_cast<char>(item.format));
      put_be<std::uint32_t>(out, static_cast<std::uint32_t>(item.data.size()));
      out += item.data;
    }
    return out;
  }

  std::optional<clip_t> decode_clip(std::string_view body) {
    reader_t r {body};
    clip_t clip;
    auto id = r.get<std::uint64_t>();
    auto flags = r.get<std::uint8_t>();
    auto count = r.get<std::uint8_t>();
    if (!id || !flags || !count) {
      return std::nullopt;
    }
    clip.id = *id;
    clip.concealed = (*flags & 1) != 0;
    for (int i = 0; i < *count; ++i) {
      auto format = r.get<std::uint8_t>();
      auto size = r.get<std::uint32_t>();
      if (!format || !size) {
        return std::nullopt;
      }
      auto data = r.bytes(*size);
      if (!data) {
        return std::nullopt;
      }
      if (*format >= static_cast<std::uint8_t>(format_e::text) && *format <= static_cast<std::uint8_t>(format_e::rtf)) {
        clip.set(static_cast<format_e>(*format), std::string {*data});
      }
    }
    return clip;
  }

  std::string make_frame(frame_e type, std::string_view body) {
    return push_channel::make_frame(static_cast<std::uint8_t>(type), body);
  }

  std::string encode_ack(std::uint64_t id, ack_e status) {
    std::string out;
    put_be<std::uint64_t>(out, id);
    out.push_back(static_cast<char>(status));
    return out;
  }

  std::optional<frame_header_t> parse_frame_header(std::string_view header, std::size_t max_body) {
    return push_channel::parse_frame_header(header, max_body);
  }

  sync_state_t::sync_state_t(board_t &board, std::size_t max_bytes):
      board {board},
      max_bytes {max_bytes} {
    std::random_device rd;
    next_id = (((std::uint64_t) rd() << 32) | rd()) % (1ull << 40) + 1;
  }

  void sync_state_t::activate() {
    // Changes made while nobody was connected are not pushed: the client pushes its own clipboard
    // on connect if it changed, and the most recent copy wins.
    last_seen = board.change_count();
    pending = false;
  }

  bool sync_state_t::poll() {
    auto count = board.change_count();
    if (count == last_seen) {
      return false;
    }
    last_seen = count;
    if (count == own_write || pending) {
      return false;
    }
    pending = true;
    return true;
  }

  sync_state_t::capture_t sync_state_t::capture(bool retried) {
    pending = false;
    auto count = board.change_count();
    // It may have changed again during the settle delay; read the newest content.
    last_seen = count;
    if (count == own_write) {
      return {};
    }
    auto result = board.read();
    if (result.status == read_result_t::status_e::empty) {
      // The change counter moves when a writer clears the clipboard, before it adds its items.
      // Look once more a little later; no further change would be signalled.
      if (!retried) {
        pending = true;
        return {true, std::nullopt};
      }
      return {};
    }
    if (result.status == read_result_t::status_e::ignored || result.clip.items.empty()) {
      return {};
    }
    if (result.clip.total_bytes() > max_bytes) {
      BOOST_LOG(warning) << "clipboard: local copy not sent: "sv << format_bytes(result.clip.total_bytes())
                         << " exceeds the "sv << format_bytes(max_bytes) << " limit ("sv << result.clip.summary() << ')';
      return {};
    }
    auto hash = result.clip.hash();
    if (last_hash && *last_hash == hash) {
      return {};
    }
    last_hash = hash;
    result.clip.id = next_id++;
    return {false, std::move(result.clip)};
  }

  ack_e sync_state_t::apply(const clip_t &clip, bool force) {
    // A local copy that has not been sent yet is newer than this one: keep it.
    if (!force && (pending || board.change_count() != last_seen)) {
      return ack_e::skipped;
    }
    auto hash = clip.hash();
    if (last_hash && *last_hash == hash) {
      return ack_e::already_present;
    }
    if (clip.items.empty() || !board.write(clip)) {
      return ack_e::failed;
    }
    own_write = board.change_count();
    last_seen = own_write;
    last_hash = hash;
    pending = false;
    return ack_e::applied;
  }

  /**
   * @brief One push channel: an upgraded TLS connection of a paired client.
   *
   * All member functions run on the connection's executor (the nvhttp HTTPS thread).
   */
  class session_t: public std::enable_shared_from_this<session_t> {
  public:
    /**
     * @brief Wrap an authorized, upgraded connection.
     *
     * @param service Owning service.
     * @param socket TLS stream.
     * @param cert_pem Client certificate.
     * @param name Paired client name.
     * @param peer Remote address for logs.
     * @param timing Check and timeout intervals.
     */
    session_t(std::weak_ptr<service_t> service, std::unique_ptr<nvhttp::SunshineHTTPS> socket, std::string cert_pem, std::string name, std::string peer, timing_t timing):
        service {std::move(service)},
        socket {std::move(socket)},
        timer {this->socket->get_executor()},
        cert_pem {std::move(cert_pem)},
        name {std::move(name)},
        peer {std::move(peer)},
        timing {timing} {
    }

    /**
     * @brief Close the socket without a TLS shutdown exchange.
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
     * @brief Send the upgrade response and start reading frames.
     */
    void start() {
      last_rx = steady_clock::now();
      BOOST_LOG(info) << "clipboard: "sv << label() << " connected"sv;
      send(std::make_shared<const std::string>(push_channel::switching_protocols(UPGRADE_PROTOCOL)));
      arm_check();
      read_header();
    }

    /**
     * @brief Answer with an HTTP error instead of starting the channel.
     *
     * @param code HTTP status code.
     * @param message Plain-text body.
     */
    void refuse(int code, std::string_view message) {
      closed = true;
      timer.cancel();
      push_channel::reject(std::move(socket), code, message);
    }

    /**
     * @brief Queue a clip for this client.
     *
     * @param clip Content to send.
     */
    void send_clip(const clip_t &clip) {
      if (closed) {
        return;
      }
      if (sent_at.size() > 64) {
        sent_at.clear();
      }
      sent_at[clip.id] = steady_clock::now();
      send(std::make_shared<const std::string>(make_frame(frame_e::clip, encode_clip(clip))));
    }

    /**
     * @brief Queue an ACK for this client.
     *
     * @param id Acknowledged clip.
     * @param status Result.
     */
    void send_ack(std::uint64_t id, ack_e status) {
      send(std::make_shared<const std::string>(make_frame(frame_e::ack, encode_ack(id, status))));
    }

    /**
     * @brief Close the channel.
     *
     * @param why Reason for logs.
     */
    void close(std::string_view why) {
      if (closed) {
        return;
      }
      closed = true;
      BOOST_LOG(info) << "clipboard: "sv << label() << " disconnected: "sv << why;
      timer.cancel();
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
     * @brief Client certificate.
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
     * @brief Schedule the periodic authorization and liveness check.
     */
    void arm_check() {
      timer.expires_after(timing.check_interval);
      timer.async_wait([self = shared_from_this()](const boost::system::error_code &ec) {
        if (ec || self->closed) {
          return;
        }
        self->check();
      });
    }

    /**
     * @brief Close the channel when the client went silent, was unpaired, or stopped streaming.
     */
    void check() {
      if (steady_clock::now() - last_rx > timing.silence_timeout) {
        close("client silent for too long"sv);
        return;
      }
      auto svc = service.lock();
      if (!svc) {
        close("service stopped"sv);
        return;
      }
      switch (svc->check_access(cert_pem)) {
        case access_e::allowed:
          arm_check();
          return;
        case access_e::disabled:
          close("clipboard sharing was turned off"sv);
          return;
        case access_e::unauthorized:
          close("client is no longer paired or enabled"sv);
          return;
        case access_e::not_streaming:
          close("stream ended"sv);
          return;
      }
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
          self->close(ec == asio::error::eof || ec == asio::ssl::error::stream_truncated ? "closed by client"sv : std::string_view {ec.message()});
          return;
        }
        auto parsed = parse_frame_header(std::string_view {self->header.data(), self->header.size()}, MAX_CLIP_BYTES + 65536);
        if (!parsed) {
          self->close("invalid frame length"sv);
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
      body.assign(size, '\0');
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
      switch (static_cast<frame_e>(type)) {
        case frame_e::ping:
          send(std::make_shared<const std::string>(make_frame(frame_e::pong, body)));
          break;
        case frame_e::clip:
          if (auto clip = decode_clip(body)) {
            if (auto svc = service.lock()) {
              svc->apply_from(std::move(*clip), weak_from_this());
            }
          } else {
            BOOST_LOG(warning) << "clipboard: malformed clip from "sv << label();
          }
          break;
        case frame_e::ack:
          {
            if (body.size() < 9) {
              break;
            }
            reader_t r {body};
            auto id = *r.get<std::uint64_t>();
            auto status = *r.get<std::uint8_t>();
            auto it = sent_at.find(id);
            std::string rtt = it == sent_at.end() ? "?"s : format_ms(elapsed_ms(it->second));
            if (it != sent_at.end()) {
              sent_at.erase(it);
            }
            static constexpr std::array<std::string_view, 4> results {"applied"sv, "already present"sv, "skipped (newer local copy)"sv, "failed"sv};
            BOOST_LOG(info) << "clipboard: clip #"sv << id << ' ' << results[std::min<std::size_t>(status, 3)] << " on "sv << label() << ", send->ack "sv << rtt;
            break;
          }
        default:
          // pong and unknown frame types need no answer
          break;
      }
      body.clear();
      body.shrink_to_fit();
      read_header();
    }

    /**
     * @brief Queue bytes for writing.
     *
     * @param data Bytes to write.
     */
    void send(std::shared_ptr<const std::string> data) {
      if (closed) {
        return;
      }
      queue.push_back(std::move(data));
      if (!writing) {
        write_next();
      }
    }

    /**
     * @brief Write the next queued buffer.
     */
    void write_next() {
      if (queue.empty() || closed) {
        writing = false;
        return;
      }
      writing = true;
      auto data = queue.front();
      asio::async_write(*socket, asio::buffer(*data), [self = shared_from_this(), data](const boost::system::error_code &ec, std::size_t) {
        if (self->closed) {
          return;
        }
        if (ec) {
          self->close("send: "s + ec.message());
          return;
        }
        self->queue.pop_front();
        self->write_next();
      });
    }

    std::weak_ptr<service_t> service;  ///< Owning service.
    std::unique_ptr<nvhttp::SunshineHTTPS> socket;  ///< TLS stream.
    asio::steady_timer timer;  ///< Periodic check.
    std::string cert_pem;  ///< Client certificate.
    std::string name;  ///< Paired client name.
    std::string peer;  ///< Remote address.
    timing_t timing;  ///< Intervals.
    std::array<char, FRAME_HEADER_SIZE> header {};  ///< Frame header being read.
    std::string body;  ///< Frame body being read.
    std::deque<std::shared_ptr<const std::string>> queue;  ///< Pending writes.
    bool writing = false;  ///< A write is in flight.
    bool closed = false;  ///< close() was called.
    steady_clock::time_point last_rx;  ///< Time of the last complete frame.
    std::unordered_map<std::uint64_t, steady_clock::time_point> sent_at;  ///< Send time per clip id, for latency logs.
  };

  service_t::service_t(std::unique_ptr<board_t> board, policy_t policy, timing_t timing):
      board {std::move(board)},
      policy {std::move(policy)},
      timing {timing} {
    if (this->board) {
      state.emplace(*this->board);
    }
  }

  service_t::~service_t() {
    stop();
  }

  void service_t::start() {
    std::lock_guard lg {mutex};
    if (started || stopping) {
      return;
    }
    started = true;
    worker = std::thread {[this]() {
      run();
    }};
  }

  void service_t::stop() {
    std::vector<std::shared_ptr<session_t>> open;
    {
      std::lock_guard lg {mutex};
      if (stopping) {
        return;
      }
      stopping = true;
      for (auto &weak : sessions) {
        if (auto s = weak.lock()) {
          open.push_back(std::move(s));
        }
      }
      sessions.clear();
      active = false;
    }
    cv.notify_all();
    if (worker.joinable()) {
      worker.join();
    }
    for (auto &s : open) {
      asio::post(s->executor(), [s]() {
        s->close("host is shutting down"sv);
      });
    }
  }

  access_e service_t::check_access(const std::string &cert_pem, std::string *client_name) const {
    return push_channel::check_access(policy, board != nullptr, cert_pem, client_name);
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
      case access_e::allowed:
        break;
      case access_e::disabled:
        BOOST_LOG(debug) << "clipboard: rejected "sv << peer << ": clipboard sharing is disabled or unsupported"sv;
        reject(std::move(sock), 403, "clipboard sharing is disabled on this host"sv);
        return;
      case access_e::unauthorized:
        BOOST_LOG(info) << "clipboard: rejected "sv << peer << ": not a paired client"sv;
        reject(std::move(sock), 401, "client is not paired"sv);
        return;
      case access_e::not_streaming:
        BOOST_LOG(debug) << "clipboard: rejected \""sv << name << "\" ("sv << peer << "): not streaming"sv;
        reject(std::move(sock), 409, "client is not streaming"sv);
        return;
    }

    auto session = std::make_shared<session_t>(weak_from_this(), std::move(sock), std::move(cert_pem), std::move(name), std::move(peer), timing);
    if (!add_session(session)) {
      BOOST_LOG(warning) << "clipboard: rejected "sv << session->label() << ": too many connections"sv;
      session->refuse(503, "too many clipboard connections"sv);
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
        auto s = weak.lock();
        if (!s) {
          return true;
        }
        if (s->cert() == session->cert()) {
          replaced.push_back(std::move(s));
          return true;
        }
        return false;
      });
      if (sessions.size() >= MAX_SESSIONS) {
        return false;
      }
      sessions.push_back(session);
      if (!active) {
        active = true;
        // Runs before the first poll: start watching from the current content.
        tasks.emplace_back([this]() {
          watch();
        });
        if (auto access = board->describe_access(); !access.empty()) {
          BOOST_LOG(info) << "clipboard: "sv << access;
        }
      }
    }
    cv.notify_all();
    for (auto &old : replaced) {
      asio::post(old->executor(), [old]() {
        old->close("replaced by a new connection from the same client"sv);
      });
    }
    return true;
  }

  void service_t::remove_session(const session_t *session) {
    {
      std::lock_guard lg {mutex};
      std::erase_if(sessions, [session](const std::weak_ptr<session_t> &weak) {
        auto s = weak.lock();
        return !s || s.get() == session;
      });
      if (sessions.empty() && active) {
        active = false;
        BOOST_LOG(debug) << "clipboard: no clients left, idle"sv;
      }
    }
    cv.notify_all();
  }

  std::size_t service_t::session_count() const {
    std::lock_guard lg {mutex};
    return std::ranges::count_if(sessions, [](const std::weak_ptr<session_t> &weak) {
      return !weak.expired();
    });
  }

  bool service_t::post(std::function<void()> task) {
    {
      std::lock_guard lg {mutex};
      if (stopping) {
        return false;
      }
      tasks.push_back(std::move(task));
    }
    cv.notify_all();
    return true;
  }

  void service_t::broadcast(const clip_t &clip, const session_t *except) {
    std::vector<std::shared_ptr<session_t>> targets;
    {
      std::lock_guard lg {mutex};
      if (stopping) {
        return;
      }
      for (auto &weak : sessions) {
        if (auto s = weak.lock(); s && s.get() != except) {
          targets.push_back(std::move(s));
        }
      }
    }
    if (targets.empty()) {
      return;
    }
    auto shared = std::make_shared<const clip_t>(clip);
    for (auto &s : targets) {
      asio::post(s->executor(), [s, shared]() {
        s->send_clip(*shared);
      });
    }
  }

  void service_t::apply_from(clip_t clip, const std::weak_ptr<session_t> &from) {
    post([this, clip = std::move(clip), from]() {
      auto source = from.lock();
      auto label = source ? source->label() : "client"s;
      auto t0 = steady_clock::now();
      ack_e status = ack_e::failed;
      if (clip.total_bytes() > MAX_CLIP_BYTES) {
        BOOST_LOG(warning) << "clipboard: clip #"sv << clip.id << " from "sv << label << " not applied: over the size limit"sv;
      } else {
        status = state->apply(clip);
        switch (status) {
          case ack_e::applied:
            BOOST_LOG(info) << "clipboard: clip #"sv << clip.id << " from "sv << label << " applied ["sv << clip.summary() << "] in "sv << format_ms(elapsed_ms(t0));
            // Other clients get it too; the sender already has it.
            broadcast(clip, source.get());
            break;
          case ack_e::skipped:
            BOOST_LOG(info) << "clipboard: clip #"sv << clip.id << " from "sv << label << " not applied: a newer local copy is in progress"sv;
            if (watching) {
              // The newer copy may not have been reported, and nothing else would pick it up.
              check_soon();
            }
            break;
          case ack_e::failed:
            BOOST_LOG(warning) << "clipboard: clip #"sv << clip.id << " from "sv << label << " could not be written ["sv << clip.summary() << ']';
            break;
          case ack_e::already_present:
            break;
        }
      }
      if (source) {
        asio::post(source->executor(), [source, id = clip.id, status]() {
          source->send_ack(id, status);
        });
      }
    });
  }

  std::optional<std::string> service_t::read_text() {
    if (!board) {
      return std::nullopt;
    }
    auto promise = std::make_shared<std::promise<std::optional<std::string>>>();
    auto future = promise->get_future();
    auto posted = post([this, promise]() {
      auto result = board->read();
      if (result.status != read_result_t::status_e::ok) {
        promise->set_value(std::string {});
        return;
      }
      auto text = result.clip.get(format_e::text);
      promise->set_value(text ? *text : std::string {});
    });
    if (!posted || future.wait_for(2s) != std::future_status::ready) {
      return std::nullopt;
    }
    try {
      return future.get();
    } catch (const std::future_error &) {
      return std::nullopt;
    }
  }

  bool service_t::write_text(std::string text) {
    if (!board) {
      return false;
    }
    clip_t clip;
    clip.set(format_e::text, std::move(text));
    auto promise = std::make_shared<std::promise<bool>>();
    auto future = promise->get_future();
    auto posted = post([this, promise, clip = std::move(clip)]() {
      auto status = state->apply(clip, true);
      if (status == ack_e::applied) {
        BOOST_LOG(info) << "clipboard: text from a one-shot request applied ["sv << clip.summary() << ']';
        broadcast(clip, nullptr);
      }
      promise->set_value(status == ack_e::applied || status == ack_e::already_present);
    });
    if (!posted || future.wait_for(2s) != std::future_status::ready) {
      return false;
    }
    try {
      return future.get();
    } catch (const std::future_error &) {
      return false;
    }
  }

  void service_t::watch() {
    // Reports start before the current content is recorded, so that no change falls in between.
    watching = board->start_watching([this]() {
      check_soon();
    });
    state->activate();
    BOOST_LOG(debug) << "clipboard: watching the local clipboard"sv << (watching ? ""sv : " (polling)"sv);
  }

  void service_t::unwatch() {
    if (std::exchange(watching, false)) {
      board->stop_watching();
    }
  }

  void service_t::check_soon() {
    {
      std::lock_guard lg {mutex};
      changed = true;
    }
    cv.notify_all();
  }

  void service_t::run() {
    platf::set_thread_name("clipboard");
    std::unique_lock lk {mutex};
    auto next_poll = steady_clock::now();
    std::optional<steady_clock::time_point> capture_at;
    steady_clock::time_point detected_at;
    bool retried = false;
    bool was_active = false;

    while (!stopping) {
      if (!tasks.empty()) {
        auto task = std::move(tasks.front());
        tasks.pop_front();
        lk.unlock();
        task();
        lk.lock();
        continue;
      }
      if (!active) {
        capture_at.reset();
        was_active = false;
        if (watching) {
          lk.unlock();
          unwatch();
          lk.lock();
          continue;
        }
        cv.wait(lk, [this]() {
          return stopping || !tasks.empty() || active;
        });
        continue;
      }
      auto now = steady_clock::now();
      if (!was_active) {
        was_active = true;
        next_poll = now + timing.poll_interval;
        continue;
      }
      // Reported changes are checked at once. One that comes during the settle delay is checked after the capture.
      const auto check_at = !watching ? next_poll : changed && !capture_at ? now : steady_clock::time_point::max();
      const auto due = capture_at ? std::min(*capture_at, check_at) : check_at;
      if (now < due) {
        auto wake = [this, capture_pending = capture_at.has_value()]() {
          return stopping || !tasks.empty() || !active || (watching && changed && !capture_pending);
        };
        if (due == steady_clock::time_point::max()) {
          cv.wait(lk, wake);
        } else {
          cv.wait_until(lk, due, wake);
        }
        continue;
      }
      if (now >= check_at) {
        changed = false;
      }

      lk.unlock();
      if (capture_at && now >= *capture_at) {
        capture_at.reset();
        auto result = state->capture(retried);
        if (result.retry) {
          retried = true;
          capture_at = now + timing.empty_retry_delay;
        } else {
          retried = false;
          if (result.clip) {
            BOOST_LOG(info) << "clipboard: local copy sent: clip #"sv << result.clip->id << " ["sv << result.clip->summary()
                            << "] (detect->send "sv << format_ms(elapsed_ms(detected_at)) << ')';
            broadcast(*result.clip, nullptr);
          }
        }
      }
      if (now >= check_at) {
        next_poll = now + timing.poll_interval;
        if (!capture_at && state->poll()) {
          detected_at = now;
          retried = false;
          capture_at = now + timing.settle_delay;
        }
      }
      lk.lock();
    }
    lk.unlock();
    unwatch();
  }
}  // namespace clipboard
