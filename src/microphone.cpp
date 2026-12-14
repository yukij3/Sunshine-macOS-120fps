/**
 * @file src/microphone.cpp
 * @brief Definitions for playing a paired client's microphone on the host.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <utility>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "logging.h"
#include "microphone.h"
#include "nvhttp.h"
#include "platform/common.h"

using namespace std::literals;

namespace microphone {
  namespace asio = boost::asio;
  using steady_clock = std::chrono::steady_clock;

  namespace {
    /**
     * @brief Round up to a power of two.
     *
     * @param value Minimum value.
     * @return Smallest power of two that is at least value (and at least 2).
     */
    std::size_t round_up_pow2(std::size_t value) {
      std::size_t out = 2;
      while (out < value) {
        out <<= 1;
      }
      return out;
    }

    /**
     * @brief Samples in a duration at the channel's sample rate.
     *
     * @param duration Duration.
     * @return Sample count.
     */
    std::size_t samples_in(std::chrono::milliseconds duration) {
      return static_cast<std::size_t>(duration.count()) * SAMPLE_RATE / 1000;
    }

    /**
     * @brief Make text safe and short enough for a log line.
     *
     * @param text Text received from a client.
     * @return At most 200 printable characters.
     */
    std::string printable(std::string_view text) {
      std::string out;
      for (char c : text.substr(0, 200)) {
        out.push_back(static_cast<unsigned char>(c) < 0x20 ? ' ' : c);
      }
      return out;
    }
  }  // namespace

  std::string make_frame(frame_e type, std::string_view body) {
    return push_channel::make_frame(static_cast<std::uint8_t>(type), body);
  }

  std::optional<hello_t> parse_hello(std::string_view body, std::string &error) {
    auto json = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
      error = "hello is not a JSON object";
      return std::nullopt;
    }
    hello_t hello;
    auto number = [&json](const char *key, std::uint32_t &out) {
      auto it = json.find(key);
      if (it != json.end() && it->is_number_unsigned() && it->get<std::uint64_t>() <= UINT32_MAX) {
        out = it->get<std::uint32_t>();
      }
    };
    auto text = [&json](const char *key, std::string &out) {
      auto it = json.find(key);
      if (it != json.end() && it->is_string()) {
        out = it->get<std::string>();
      }
    };
    number("rate", hello.rate);
    number("channels", hello.channels);
    number("frame_ms", hello.frame_ms);
    text("format", hello.format);
    text("client", hello.client);
    if (hello.rate != SAMPLE_RATE || hello.channels != 1 || hello.format != "s16le") {
      error = "unsupported audio format (rate "s + std::to_string(hello.rate) + ", channels " + std::to_string(hello.channels) + ", format \"" + printable(hello.format) +
              "\"); this host accepts rate 48000, channels 1, format s16le";
      return std::nullopt;
    }
    return hello;
  }

  void s16le_to_float(std::string_view pcm, float *out) {
    const auto count = pcm.size() / 2;
    const auto *bytes = reinterpret_cast<const unsigned char *>(pcm.data());
    for (std::size_t i = 0; i < count; ++i) {
      const auto sample = static_cast<std::int16_t>(static_cast<std::uint16_t>(bytes[2 * i] | (bytes[2 * i + 1] << 8)));
      out[i] = static_cast<float>(sample) * (1.0f / 32768.0f);
    }
  }

  jitter_buffer_t::jitter_buffer_t(std::size_t capacity, std::size_t prime, std::size_t max, std::uint32_t sample_rate):
      ring(round_up_pow2(capacity), 0.0f),
      mask {ring.size() - 1},
      prime_level {prime},
      max_level {std::max(max, prime)},
      sample_rate {sample_rate} {
  }

  std::size_t jitter_buffer_t::write(const float *in, std::size_t count) {
    const auto h = head.load(std::memory_order_relaxed);
    const auto t = tail.load(std::memory_order_acquire);
    const auto space = ring.size() - (h - t);
    const auto n = std::min(count, space);
    if (n < count) {
      dropped.fetch_add(count - n, std::memory_order_relaxed);
    }
    const auto start = h & mask;
    const auto first = std::min(n, ring.size() - start);
    std::copy_n(in, first, ring.data() + start);
    std::copy_n(in + first, n - first, ring.data());
    head.store(h + n, std::memory_order_release);
    return n;
  }

  void jitter_buffer_t::read(float *out, std::size_t count) {
    auto t = tail.load(std::memory_order_relaxed);
    const auto h = head.load(std::memory_order_acquire);
    auto available = h - t;
    level_sum.fetch_add(available, std::memory_order_relaxed);
    level_count.fetch_add(1, std::memory_order_relaxed);

    // An output buffer larger than the prime level must not underrun on every call.
    const auto prime = std::max(prime_level, count);
    if (!primed.load(std::memory_order_relaxed)) {
      if (available < prime) {
        std::fill_n(out, count, 0.0f);
        return;
      }
      primed.store(true, std::memory_order_relaxed);
    }
    if (available > std::max(max_level, prime + count)) {
      const auto drop = available - prime;
      t += drop;
      available -= drop;
      dropped.fetch_add(drop, std::memory_order_relaxed);
    }

    const auto n = std::min(available, count);
    const auto start = t & mask;
    const auto first = std::min(n, ring.size() - start);
    std::copy_n(ring.data() + start, first, out);
    std::copy_n(ring.data(), n - first, out + first);
    tail.store(t + n, std::memory_order_release);
    if (n < count) {
      std::fill_n(out + n, count - n, 0.0f);
      underruns.fetch_add(1, std::memory_order_relaxed);
      primed.store(false, std::memory_order_relaxed);
    }
  }

  void jitter_buffer_t::flush() {
    tail.store(head.load(std::memory_order_acquire), std::memory_order_release);
    primed.store(false, std::memory_order_relaxed);
  }

  std::size_t jitter_buffer_t::buffered() const {
    return head.load(std::memory_order_acquire) - tail.load(std::memory_order_acquire);
  }

  buffer_stats_t jitter_buffer_t::take_stats() {
    buffer_stats_t stats;
    stats.underruns = underruns.exchange(0, std::memory_order_relaxed);
    stats.dropped = dropped.exchange(0, std::memory_order_relaxed);
    const auto sum = level_sum.exchange(0, std::memory_order_relaxed);
    const auto reads = level_count.exchange(0, std::memory_order_relaxed);
    if (reads > 0 && sample_rate > 0) {
      stats.avg_buffered_ms = static_cast<double>(sum) / static_cast<double>(reads) * 1000.0 / sample_rate;
    }
    return stats;
  }

  /**
   * @brief The microphone channel: an upgraded TLS connection of a paired client.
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
     * @param timing Ping, check and timeout intervals.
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
      auto now = steady_clock::now();
      last_rx = now;
      next_ping = now + timing.ping_interval;
      next_check = now + timing.check_interval;
      BOOST_LOG(info) << "microphone: "sv << label() << " connected"sv;
      send(push_channel::switching_protocols(UPGRADE_PROTOCOL));
      arm_tick();
      read_header();
    }

    /**
     * @brief Queue a frame for this client.
     *
     * @param type Frame type.
     * @param body Frame body.
     */
    void send_frame(frame_e type, std::string_view body = {}) {
      send(make_frame(type, body));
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
      BOOST_LOG(info) << "microphone: "sv << label() << " disconnected: "sv << why;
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
      if (closing) {
        close(*closing);
        return;
      }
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
            close("microphone passthrough was turned off"sv);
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
        std::string body(8, '\0');
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
        for (int i = 7; i >= 0; --i, ms >>= 8) {
          body[i] = static_cast<char>(ms & 0xFF);
        }
        send_frame(frame_e::ping, body);
      }
      arm_tick();
    }

    /**
     * @brief Send an error to the client and close once it is written.
     *
     * @param message Error text for the client.
     * @param why Reason for logs.
     */
    void fail(std::string_view message, std::string why) {
      send_frame(frame_e::error, message);
      closing = std::move(why);
      if (!writing) {
        close(*closing);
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
      switch (static_cast<frame_e>(type)) {
        case frame_e::hello:
          {
            std::string error;
            auto hello = parse_hello(body, error);
            if (!hello) {
              BOOST_LOG(warning) << "microphone: "sv << label() << " sent an unusable hello: "sv << error;
              fail(error, "invalid hello"s);
              return;
            }
            BOOST_LOG(debug) << "microphone: "sv << label() << " hello: "sv << hello->rate << " Hz, "sv << hello->channels << " ch, "sv << hello->format
                             << ", "sv << hello->frame_ms << " ms frames, client \""sv << printable(hello->client) << '"';
            hello_ok = true;
            if (auto svc = service.lock()) {
              svc->hello_from(this);
            }
            break;
          }
        case frame_e::audio:
          if (hello_ok) {
            if (auto svc = service.lock()) {
              svc->audio_from(this, body, scratch);
            }
          }
          break;
        case frame_e::ping:
          send_frame(frame_e::pong, body);
          break;
        case frame_e::error:
          BOOST_LOG(info) << "microphone: "sv << label() << " reports: "sv << printable(body);
          break;
        default:
          // pong, host-to-client types and unknown types need no answer
          break;
      }
      read_header();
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
        close("client does not read (send queue over 1 MB)"sv);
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
      if (closed) {
        writing = false;
        return;
      }
      if (queue.empty()) {
        writing = false;
        if (closing) {
          close(*closing);
        }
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
    std::string cert_pem;  ///< Client certificate.
    std::string name;  ///< Paired client name.
    std::string peer;  ///< Remote address.
    timing_t timing;  ///< Intervals.
    std::array<char, push_channel::FRAME_HEADER_SIZE> header {};  ///< Frame header being read.
    std::string body;  ///< Frame body being read; keeps its capacity between frames.
    std::vector<float> scratch;  ///< Sample conversion buffer.
    std::deque<std::string> queue;  ///< Pending writes.
    std::size_t queued_bytes = 0;  ///< Bytes in queue.
    bool writing = false;  ///< A write is in flight.
    bool closed = false;  ///< close() was called.
    bool hello_ok = false;  ///< A valid hello was received.
    std::optional<std::string> closing;  ///< Close with this reason once the queue is written.
    steady_clock::time_point last_rx;  ///< Time of the last complete frame.
    steady_clock::time_point next_ping;  ///< When to ping next.
    steady_clock::time_point next_check;  ///< When to re-check authorization next.
  };

  service_t::service_t(std::unique_ptr<output_t> output, push_channel::policy_t policy, timing_t timing):
      output {std::move(output)},
      policy {std::move(policy)},
      timing {timing},
      buffer {samples_in(std::chrono::milliseconds {1400}), samples_in(timing.prime), samples_in(timing.max_buffer)} {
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
    std::shared_ptr<session_t> open;
    {
      std::lock_guard lg {mutex};
      if (stopping) {
        return;
      }
      stopping = true;
      open = current.lock();
      current.reset();
      hello_ok = false;
    }
    cv.notify_all();
    if (worker.joinable()) {
      worker.join();
    }
    if (open) {
      asio::post(open->executor(), [open]() {
        open->close("host is shutting down"sv);
      });
    }
  }

  push_channel::access_e service_t::check_access(const std::string &cert_pem, std::string *client_name) const {
    return push_channel::check_access(policy, output != nullptr, cert_pem, client_name);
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
        BOOST_LOG(debug) << "microphone: rejected "sv << peer << ": microphone passthrough is disabled or unsupported"sv;
        reject(std::move(sock), 403, supported() ? "microphone passthrough is disabled on this host"sv : "microphone passthrough is not supported on this host"sv);
        return;
      case push_channel::access_e::unauthorized:
        BOOST_LOG(info) << "microphone: rejected "sv << peer << ": not a paired client"sv;
        reject(std::move(sock), 401, "client is not paired"sv);
        return;
      case push_channel::access_e::not_streaming:
        BOOST_LOG(debug) << "microphone: rejected \""sv << name << "\" ("sv << peer << "): not streaming"sv;
        reject(std::move(sock), 409, "client is not streaming"sv);
        return;
    }

    boost::system::error_code ec;
    sock->lowest_layer().set_option(asio::ip::tcp::no_delay(true), ec);
    auto session = std::make_shared<session_t>(weak_from_this(), std::move(sock), std::move(cert_pem), std::move(name), std::move(peer), timing);
    if (!add_session(session)) {
      // The service is shutting down; dropping the session closes the connection.
      return;
    }
    session->start();
  }

  bool service_t::add_session(const std::shared_ptr<session_t> &session) {
    std::shared_ptr<session_t> replaced;
    {
      std::lock_guard lg {mutex};
      if (stopping) {
        return false;
      }
      replaced = current.lock();
      current = session;
      hello_ok = false;
      dirty = true;
    }
    cv.notify_all();
    if (replaced) {
      asio::post(replaced->executor(), [replaced]() {
        replaced->close("replaced by a new connection"sv);
      });
    }
    return true;
  }

  void service_t::remove_session(const session_t *session) {
    {
      std::lock_guard lg {mutex};
      auto s = current.lock();
      if (s && s.get() != session) {
        return;
      }
      current.reset();
      hello_ok = false;
      dirty = true;
    }
    cv.notify_all();
  }

  void service_t::hello_from(const session_t *session) {
    {
      std::lock_guard lg {mutex};
      if (current.lock().get() != session) {
        return;
      }
      hello_ok = true;
      ++generation;
      dirty = true;
    }
    cv.notify_all();
  }

  void service_t::audio_from(const session_t *session, std::string_view pcm, std::vector<float> &scratch) {
    if (active_session.load(std::memory_order_acquire) != session) {
      return;
    }
    frames_received.fetch_add(1, std::memory_order_relaxed);
    const auto count = pcm.size() / 2;
    if (scratch.size() < count) {
      scratch.resize(count);
    }
    s16le_to_float(pcm, scratch.data());
    buffer.write(scratch.data(), count);
  }

  std::size_t service_t::session_count() const {
    std::lock_guard lg {mutex};
    return current.expired() ? 0 : 1;
  }

  void service_t::notify(bool device_change) {
    {
      std::lock_guard lg {mutex};
      dirty = true;
      if (device_change) {
        ++generation;
      }
    }
    cv.notify_all();
  }

  void service_t::run() {
    platf::set_thread_name("microphone");
    std::unique_lock lk {mutex};
    while (!stopping) {
      dirty = false;
      auto next = evaluate(lk);
      if (stopping) {
        break;
      }
      auto woken = [this]() {
        return stopping || dirty;
      };
      if (next) {
        cv.wait_until(lk, *next, woken);
      } else {
        cv.wait(lk, woken);
      }
    }
    // current was reset by stop(): the next evaluation stops the output and stops watching.
    evaluate(lk);
  }

  std::optional<steady_clock::time_point> service_t::evaluate(std::unique_lock<std::mutex> &lk) {
    auto session = current.lock();
    const bool ready = session && hello_ok;
    const auto gen = generation;
    lk.unlock();

    if (session.get() != evaluated_session) {
      // A new client logs a missing device once and retries a start that failed for the previous one.
      evaluated_session = session.get();
      missing_logged = false;
      failed_generation.reset();
    }
    if (session && !watching && output) {
      output->watch([this]() {
        notify(true);
      });
      watching = true;
    }

    target_status_t status;
    if (session && output) {
      status = output->status();
    }
    const auto now = steady_clock::now();
    if (status.demand) {
      demand_seen = now;
    }
    const bool demand = status.demand || (playing_session && now - demand_seen < timing.stop_delay);
    const bool want = ready && status.present && demand;

    // Devices changed while playing: the output may be left on a device that was re-created. Restart it silently;
    // the client keeps sending.
    bool restart_failed = false;
    if (playing_session && want && playing_session == session && gen != playing_generation) {
      playing_generation = gen;
      if (!output->running_on_target()) {
        active_session.store(nullptr, std::memory_order_release);
        output->stop();
        buffer.flush();
        std::string error;
        if (output->start(buffer, error)) {
          active_session.store(session.get(), std::memory_order_release);
          BOOST_LOG(info) << "microphone: output device \""sv << output->describe() << "\" changed, playback restarted"sv;
        } else {
          restart_failed = true;
          failed_generation = gen;
          BOOST_LOG(warning) << "microphone: output device \""sv << output->describe() << "\" changed and cannot be restarted: "sv << error;
        }
      }
    }

    if (playing_session && (!want || playing_session != session || restart_failed)) {
      active_session.store(nullptr, std::memory_order_release);
      output->stop();
      const auto stats = buffer.take_stats();
      std::array<char, 32> avg {};
      std::snprintf(avg.data(), avg.size(), "%.1f", stats.avg_buffered_ms);
      BOOST_LOG(info) << "microphone: "sv << playing_session->label() << " stopped (frames "sv << frames_received.exchange(0) << ", underruns "sv << stats.underruns
                      << ", drops "sv << stats.dropped << ", avg buffer "sv << avg.data() << " ms)"sv;
      asio::post(playing_session->executor(), [s = playing_session]() {
        s->send_frame(frame_e::stop);
      });
      playing_session.reset();
    }

    if (ready && !status.present) {
      if (!missing_logged) {
        missing_logged = true;
        BOOST_LOG(warning) << "microphone: output device \""sv << output->describe() << "\" not found; "sv << session->label()
                           << " stays connected but stopped until it appears"sv;
      }
    } else if (status.present) {
      missing_logged = false;
    }

    if (want && !playing_session && failed_generation != gen) {
      buffer.flush();
      buffer.take_stats();
      frames_received = 0;
      std::string error;
      if (output->start(buffer, error)) {
        failed_generation.reset();
        playing_generation = gen;
        playing_session = session;
        active_session.store(session.get(), std::memory_order_release);
        BOOST_LOG(info) << "microphone: "sv << session->label() << " started, playing into \""sv << output->describe() << '"';
        asio::post(session->executor(), [session]() {
          session->send_frame(frame_e::start);
        });
      } else {
        failed_generation = gen;
        BOOST_LOG(warning) << "microphone: cannot play into \""sv << output->describe() << "\": "sv << error << "; "sv << session->label() << " stays connected but stopped"sv;
        asio::post(session->executor(), [session, error]() {
          session->send_frame(frame_e::error, "host cannot play the microphone: "s + error);
        });
      }
    }

    if (!session && watching) {
      output->unwatch();
      watching = false;
    }

    std::optional<steady_clock::time_point> next;
    if (playing_session && !status.demand) {
      next = demand_seen + timing.stop_delay;
    }
    lk.lock();
    return next;
  }
}  // namespace microphone
