/**
 * @file src/microphone.h
 * @brief Declarations for playing a paired client's microphone on the host.
 *
 * A paired client opens a channel on the GameStream HTTPS port with `GET /actions/microphone` and
 * `Upgrade: sunshine-microphone/1`, using the same client-certificate authorization and stream check as the clipboard
 * channel. After `101 Switching Protocols` the client says hello, the host tells it when to start and stop, and the
 * client sends 48 kHz mono 16-bit PCM. The host plays it into an output device; with the Sunshine Microphone driver
 * that device loops it back as an input that any app can record. See docs/microphone.md for the wire format.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "push_channel.h"

namespace nvhttp {
  class SunshineHTTPS;
}  // namespace nvhttp

namespace microphone {
  constexpr std::string_view UPGRADE_PROTOCOL = "sunshine-microphone/1";  ///< Value of the HTTP Upgrade header for the channel.
  constexpr std::string_view RESOURCE_PATH = "/actions/microphone";  ///< Path of the microphone resource on the GameStream HTTPS port.
  constexpr std::size_t MAX_BODY_BYTES = 64u << 10;  ///< Largest frame body; a larger frame closes the connection.
  constexpr std::size_t MAX_QUEUED_BYTES = 1u << 20;  ///< Unsent bytes above which a channel is closed (a client that does not read).
  constexpr std::uint32_t SAMPLE_RATE = 48000;  ///< The only accepted sample rate, in hertz.
  constexpr std::string_view FEED_DEVICE_UID = "SunshineMicrophoneFeed_UID";  ///< Hidden output device of the Sunshine Microphone driver.
  constexpr std::string_view FEED_DEVICE_NAME = "Sunshine Microphone Feed";  ///< Name of the hidden output device.
  constexpr std::string_view MIC_DEVICE_UID = "SunshineMicrophone_UID";  ///< Visible input device that apps record from.
  constexpr std::string_view MIC_DEVICE_NAME = "Sunshine Microphone";  ///< Name of the visible input device.

  /**
   * @brief Frame types of the microphone channel.
   */
  enum class frame_e : std::uint8_t {
    hello = 1,  ///< Client to host, sent first: UTF-8 JSON describing the audio format.
    start = 2,  ///< Host to client, empty: open the microphone and start sending audio.
    stop = 3,  ///< Host to client, empty: close the microphone and stop sending.
    audio = 4,  ///< Client to host: interleaved s16le PCM, mono, 48 kHz.
    error = 5,  ///< Either direction: UTF-8 text, informational.
    ping = 6,  ///< Either direction: any body, answered with a pong carrying the same body.
    pong = 7,  ///< Answer to a ping.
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
   * @brief Audio format announced by a client.
   */
  struct hello_t {
    std::uint32_t rate = 0;  ///< Sample rate in hertz.
    std::uint32_t channels = 0;  ///< Channel count.
    std::string format;  ///< Sample format, such as "s16le".
    std::uint32_t frame_ms = 0;  ///< Usual audio frame duration in milliseconds (informational).
    std::string client;  ///< Client program name (informational).
  };

  /**
   * @brief Parse and validate a hello frame body.
   *
   * @param body UTF-8 JSON such as `{"rate":48000,"channels":1,"format":"s16le","frame_ms":10,"client":"x"}`.
   * @param error Receives the reason when the hello is rejected.
   * @return The hello when it is well formed and asks for 48 kHz mono s16le, otherwise nothing.
   */
  std::optional<hello_t> parse_hello(std::string_view body, std::string &error);

  /**
   * @brief Convert little-endian signed 16-bit samples to float.
   *
   * @param pcm Sample bytes; a trailing odd byte is ignored.
   * @param out Receives pcm.size() / 2 samples in [-1, 1).
   */
  void s16le_to_float(std::string_view pcm, float *out);

  /**
   * @brief Counters of a jitter buffer since the last take_stats().
   */
  struct buffer_stats_t {
    std::uint64_t underruns = 0;  ///< Times the buffer ran dry while playing and had to prime again.
    std::uint64_t dropped = 0;  ///< Samples discarded because the buffer was too full.
    double avg_buffered_ms = 0;  ///< Average fill level seen by the consumer.
  };

  /**
   * @brief Lock-free single-producer single-consumer jitter buffer of mono float samples.
   *
   * The network thread writes; the audio thread reads. Before playing, the reader waits until the prime level is
   * buffered and outputs silence meanwhile. When the level grows past the maximum (clock drift or a burst), the
   * reader drops the oldest samples down to the prime level. When it runs dry, the reader outputs what is left
   * followed by silence and primes again. Neither side allocates or locks.
   */
  class jitter_buffer_t {
  public:
    /**
     * @brief Create a buffer.
     *
     * @param capacity Ring size in samples; rounded up to a power of two.
     * @param prime Samples to buffer before playing.
     * @param max Fill level above which the oldest samples are dropped.
     * @param sample_rate Samples per second, for statistics.
     */
    jitter_buffer_t(std::size_t capacity, std::size_t prime, std::size_t max, std::uint32_t sample_rate = SAMPLE_RATE);

    jitter_buffer_t(const jitter_buffer_t &) = delete;
    jitter_buffer_t &operator=(const jitter_buffer_t &) = delete;

    /**
     * @brief Append samples (producer side). Samples that do not fit are dropped.
     *
     * @param in Samples.
     * @param count Sample count.
     * @return Samples stored.
     */
    std::size_t write(const float *in, std::size_t count);

    /**
     * @brief Fill an output buffer (consumer side). Always produces count samples.
     *
     * @param out Destination.
     * @param count Samples wanted.
     */
    void read(float *out, std::size_t count);

    /**
     * @brief Discard everything buffered and prime again (consumer side; call only while no reader runs).
     */
    void flush();

    /**
     * @brief Samples currently buffered.
     *
     * @return Fill level.
     */
    std::size_t buffered() const;

    /**
     * @brief Whether the reader is playing rather than priming.
     *
     * @return True after the prime level was reached and until the next underrun or flush.
     */
    bool playing() const {
      return primed.load(std::memory_order_relaxed);
    }

    /**
     * @brief Get and reset the counters.
     *
     * @return Counters since the previous call.
     */
    buffer_stats_t take_stats();

  private:
    std::vector<float> ring;  ///< Sample storage.
    std::size_t mask;  ///< ring.size() - 1.
    std::size_t prime_level;  ///< Samples to buffer before playing.
    std::size_t max_level;  ///< Fill level that triggers dropping.
    std::uint32_t sample_rate;  ///< For statistics.
    std::atomic<std::size_t> head {0};  ///< Total samples written; owned by the producer.
    std::atomic<std::size_t> tail {0};  ///< Total samples read or dropped; owned by the consumer.
    std::atomic<bool> primed {false};  ///< Consumer state, readable by others.
    std::atomic<std::uint64_t> underruns {0};  ///< Counter.
    std::atomic<std::uint64_t> dropped {0};  ///< Counter.
    std::atomic<std::uint64_t> level_sum {0};  ///< Sum of fill levels seen by read().
    std::atomic<std::uint64_t> level_count {0};  ///< Number of read() calls summed.
  };

  /**
   * @brief State of the target output device.
   */
  struct target_status_t {
    bool present = false;  ///< The output device exists.
    bool demand = false;  ///< Something records the microphone (or the target is not the Sunshine Microphone feed).
  };

  /**
   * @brief Platform audio output that plays the client's microphone.
   *
   * All calls come from the service's worker thread.
   */
  class output_t {
  public:
    virtual ~output_t() = default;

    /**
     * @brief Name of the target device for logs.
     *
     * @return Device name or UID as configured.
     */
    virtual std::string describe() const = 0;

    /**
     * @brief Start watching for device and demand changes.
     *
     * @param changed Called from any thread when status() may have changed.
     */
    virtual void watch(std::function<void()> changed) = 0;

    /**
     * @brief Stop watching. No callback runs after this returns.
     */
    virtual void unwatch() = 0;

    /**
     * @brief Look up the target device and the demand for the microphone.
     *
     * @return Current status.
     */
    virtual target_status_t status() = 0;

    /**
     * @brief Start playing from a jitter buffer into the target device.
     *
     * @param buffer Samples to play; read on the audio thread until stop().
     * @param error Receives the reason on failure.
     * @return True when the device is running.
     */
    virtual bool start(jitter_buffer_t &buffer, std::string &error) = 0;

    /**
     * @brief Stop playing. The buffer is no longer read after this returns.
     */
    virtual void stop() = 0;

    /**
     * @brief Check that the running output still plays into the current target.
     *
     * Devices can be re-created while the output runs (the audio service restarted, a driver was reinstalled), which
     * leaves the output on a device that no longer exists.
     *
     * @return False when the output must be restarted to reach the target.
     */
    virtual bool running_on_target() = 0;
  };

  /**
   * @brief Timing of the microphone service. Tests shorten these.
   */
  struct timing_t {
    std::chrono::milliseconds tick {1000};  ///< How often each channel checks for silence.
    std::chrono::milliseconds ping_interval {5000};  ///< How often the host pings the client.
    std::chrono::milliseconds check_interval {5000};  ///< How often each channel re-checks its authorization.
    std::chrono::milliseconds silence_timeout {15000};  ///< A channel that receives nothing for this long is closed.
    std::chrono::milliseconds stop_delay {2000};  ///< How long nothing must record before the client is told to stop.
    std::chrono::milliseconds prime {30};  ///< Audio buffered before playing.
    std::chrono::milliseconds max_buffer {150};  ///< Buffered audio above which the oldest is dropped.
  };

  class session_t;

  /**
   * @brief Microphone passthrough service: one platform output, at most one client channel.
   *
   * A worker thread decides when the client should send audio and starts and stops the platform output. The
   * platform output is watched only while a client is connected, so the service costs nothing while idle.
   */
  class service_t: public std::enable_shared_from_this<service_t> {
  public:
    /**
     * @brief Create the service. Call start() before use.
     *
     * @param output Platform output, or nullptr when the platform has none.
     * @param policy Access policy.
     * @param timing Intervals.
     */
    service_t(std::unique_ptr<output_t> output, push_channel::policy_t policy, timing_t timing = {});

    /**
     * @brief Stop the worker thread.
     */
    ~service_t();

    service_t(const service_t &) = delete;
    service_t &operator=(const service_t &) = delete;

    /**
     * @brief Start the worker thread.
     */
    void start();

    /**
     * @brief Stop the worker thread, the output and the channel. Call before the owning io_context is destroyed.
     */
    void stop();

    /**
     * @brief Decide whether a client may use the microphone channel.
     *
     * @param cert_pem Client certificate in PEM form.
     * @param client_name Receives the paired client's name when it is authorized.
     * @return Access decision.
     */
    push_channel::access_e check_access(const std::string &cert_pem, std::string *client_name = nullptr) const;

    /**
     * @brief Take over a connection whose request asked to upgrade to the microphone channel.
     *
     * Answers `101 Switching Protocols` and starts the channel, or writes an HTTP error and closes.
     *
     * @param socket TLS stream of the connection; ownership is taken.
     * @param path Request path.
     * @param upgrade Value of the request's Upgrade header.
     */
    void accept_upgrade(std::unique_ptr<nvhttp::SunshineHTTPS> &socket, const std::string &path, const std::string &upgrade);

    /**
     * @brief Whether the platform has an output implementation.
     *
     * @return True when microphone passthrough can work here.
     */
    bool supported() const {
      return output != nullptr;
    }

    /**
     * @brief Number of open channels (0 or 1).
     *
     * @return Channel count.
     */
    std::size_t session_count() const;

    /**
     * @brief Whether the output is running and the client was told to start.
     *
     * @return True between start and stop.
     */
    bool playing() const {
      return active_session.load() != nullptr;
    }

  private:
    friend class session_t;

    /**
     * @brief Wake the worker to re-evaluate.
     *
     * @param device_change True when the platform reported a device or demand change.
     */
    void notify(bool device_change = false);

    /**
     * @brief Register an authenticated channel, replacing the previous one.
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

    /**
     * @brief Record a valid hello from a channel.
     *
     * @param session Channel it arrived on.
     */
    void hello_from(const session_t *session);

    /**
     * @brief Queue received audio for playback. Runs on the connection's thread.
     *
     * @param session Channel it arrived on.
     * @param pcm s16le mono samples.
     * @param scratch Conversion buffer owned by the channel.
     */
    void audio_from(const session_t *session, std::string_view pcm, std::vector<float> &scratch);

    /**
     * @brief Worker thread body.
     */
    void run();

    /**
     * @brief Start or stop the output and the client to match the current state. Runs on the worker.
     *
     * @param lk Lock on mutex; released while the platform is called.
     * @return When to evaluate again at the latest.
     */
    std::optional<std::chrono::steady_clock::time_point> evaluate(std::unique_lock<std::mutex> &lk);

    std::unique_ptr<output_t> output;  ///< Platform output, or nullptr.
    push_channel::policy_t policy;  ///< Access policy.
    timing_t timing;  ///< Intervals.
    jitter_buffer_t buffer;  ///< Received audio waiting for the output.
    std::atomic<const session_t *> active_session {nullptr};  ///< Channel whose audio is played, while playing.
    std::atomic<std::uint64_t> frames_received {0};  ///< Audio frames played since the last start.

    mutable std::mutex mutex;  ///< Guards everything below.
    std::condition_variable cv;  ///< Wakes the worker.
    std::weak_ptr<session_t> current;  ///< Open channel.
    bool hello_ok = false;  ///< The open channel sent a valid hello.
    bool dirty = false;  ///< Something changed since the last evaluation.
    std::uint64_t generation = 0;  ///< Bumped on device changes and new hellos; a failed start is retried after a bump.
    bool stopping = false;  ///< stop() was called.
    bool started = false;  ///< start() was called.
    std::thread worker;  ///< Thread that owns the platform output.

    // Used by the worker thread only.
    bool watching = false;  ///< The platform output reports changes.
    std::shared_ptr<session_t> playing_session;  ///< Channel that was told to start.
    const session_t *evaluated_session = nullptr;  ///< Channel seen by the previous evaluation.
    std::chrono::steady_clock::time_point demand_seen;  ///< Last time something recorded the microphone.
    bool missing_logged = false;  ///< A missing output device was logged for this channel.
    std::optional<std::uint64_t> failed_generation;  ///< Generation in which starting the output failed.
    std::uint64_t playing_generation = 0;  ///< Generation in which the running output was last checked.
  };
}  // namespace microphone
