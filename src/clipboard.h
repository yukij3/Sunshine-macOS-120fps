/**
 * @file src/clipboard.h
 * @brief Declarations for clipboard sharing with paired clients.
 *
 * A paired client opens a long-lived channel on the GameStream HTTPS port by sending
 * `GET /actions/clipboard` with `Upgrade: sunshine-clipboard/1`. The TLS session is the one
 * nvhttp already uses, so the client is authenticated by its paired certificate and the client
 * authenticates the host by the server certificate it pinned while pairing. After
 * `101 Switching Protocols` both sides push clipboard changes as length-prefixed frames.
 * See docs/clipboard.md for the wire format.
 */
#pragma once

// standard includes
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// local includes
#include "crypto.h"
#include "push_channel.h"

namespace nvhttp {
  class SunshineHTTPS;
}  // namespace nvhttp

namespace clipboard {
  constexpr std::size_t MAX_CLIP_BYTES = 32u << 20;  ///< Largest clip (sum of all formats) that is sent or accepted.
  constexpr std::string_view UPGRADE_PROTOCOL = "sunshine-clipboard/1";  ///< Value of the HTTP Upgrade header for the push channel.
  constexpr std::string_view RESOURCE_PATH = "/actions/clipboard";  ///< Path of the clipboard resource on the GameStream HTTPS port.
  constexpr std::size_t FRAME_HEADER_SIZE = push_channel::FRAME_HEADER_SIZE;  ///< Bytes in a frame header: u32be length of type and body, then u8 type.
  constexpr std::size_t MAX_SESSIONS = 8;  ///< Upper bound on concurrently open push channels.

  /**
   * @brief Clipboard representations carried on the wire.
   */
  enum class format_e : std::uint8_t {
    text = 1,  ///< UTF-8 text with LF line endings.
    png = 2,  ///< PNG image.
    html = 3,  ///< UTF-8 HTML document or fragment.
    rtf = 4,  ///< Rich Text Format.
  };

  /**
   * @brief Frame types of the push channel.
   *
   * Values 1 and 2 are reserved (used by an earlier standalone protocol for a token handshake).
   */
  enum class frame_e : std::uint8_t {
    clip = 3,  ///< A clipboard change.
    ack = 4,  ///< Result of applying a received clip.
    ping = 5,  ///< Liveness check; the body is echoed in a pong.
    pong = 6,  ///< Answer to a ping.
  };

  /**
   * @brief Result reported in an ACK frame.
   */
  enum class ack_e : std::uint8_t {
    applied = 0,  ///< The clip is now on the receiver's clipboard.
    already_present = 1,  ///< The receiver already had this content.
    skipped = 2,  ///< A newer local copy was in progress, so the clip was not applied.
    failed = 3,  ///< The clip could not be written.
  };

  /**
   * @brief One representation of a clipboard item.
   */
  struct item_t {
    format_e format;  ///< Representation type.
    std::string data;  ///< Encoded bytes of this representation.
  };

  /**
   * @brief A clipboard change: one item in one or more representations.
   */
  struct clip_t {
    std::uint64_t id = 0;  ///< Sender-assigned identifier echoed in the ACK.
    bool concealed = false;  ///< Password-like content that receivers keep out of clipboard history.
    std::vector<item_t> items;  ///< Representations, sorted by format and unique per format.

    /**
     * @brief Sum of the sizes of all representations.
     *
     * @return Payload byte count.
     */
    std::size_t total_bytes() const;

    /**
     * @brief Hash of the content, used to suppress echoes. Ignores the id and the flags.
     *
     * @return SHA-256 over every representation's format, length and bytes.
     */
    crypto::sha256_t hash() const;

    /**
     * @brief Look up a representation.
     *
     * @param format Representation to find.
     * @return Pointer to its bytes, or nullptr when the clip does not carry it.
     */
    const std::string *get(format_e format) const;

    /**
     * @brief Add or replace a representation, keeping items sorted by format.
     *
     * @param format Representation type.
     * @param data Encoded bytes.
     */
    void set(format_e format, std::string data);

    /**
     * @brief Describe formats and sizes for logs. Never includes content.
     *
     * @return Text such as "text 12 B, html 1.2 KB [concealed]".
     */
    std::string summary() const;
  };

  /**
   * @brief Name of a format for logs.
   *
   * @param format Representation type.
   * @return Lowercase name, or "unknown".
   */
  std::string_view format_name(format_e format);

  /**
   * @brief Format a byte count for logs.
   *
   * @param bytes Byte count.
   * @return Text such as "512 B", "1.5 KB" or "3.2 MB".
   */
  std::string format_bytes(std::size_t bytes);

  /**
   * @brief Serialize the body of a CLIP frame.
   *
   * @param clip Clip to encode.
   * @return u64be id | u8 flags | u8 count | count * (u8 format | u32be length | bytes).
   */
  std::string encode_clip(const clip_t &clip);

  /**
   * @brief Parse the body of a CLIP frame. Unknown formats are skipped.
   *
   * @param body Frame body.
   * @return The clip, or nothing when the body is truncated or malformed.
   */
  std::optional<clip_t> decode_clip(std::string_view body);

  /**
   * @brief Build a complete frame.
   *
   * @param type Frame type.
   * @param body Frame body.
   * @return Header followed by the body.
   */
  std::string make_frame(frame_e type, std::string_view body);

  /**
   * @brief Build an ACK frame body.
   *
   * @param id Identifier of the acknowledged clip.
   * @param status Result of applying it.
   * @return u64be id | u8 status.
   */
  std::string encode_ack(std::uint64_t id, ack_e status);

  using frame_header_t = push_channel::frame_header_t;  ///< Decoded frame header (shared with the other push channels).

  /**
   * @brief Parse a frame header and check it against a size limit.
   *
   * @param header The FRAME_HEADER_SIZE header bytes.
   * @param max_body Largest acceptable body.
   * @return The header, or nothing when the length field is zero or exceeds the limit.
   */
  std::optional<frame_header_t> parse_frame_header(std::string_view header, std::size_t max_body);

  /**
   * @brief Outcome of reading the local clipboard.
   */
  struct read_result_t {
    /**
     * @brief Reading outcomes.
     */
    enum class status_e {
      ok,  ///< `clip` holds the content (it may still have no supported formats).
      empty,  ///< The clipboard has no items yet; a writer may still be adding them.
      ignored,  ///< The content must not be synced (transient, auto-generated, or access denied).
    };

    status_e status = status_e::empty;  ///< Outcome.
    clip_t clip;  ///< Content when the status is ok.
  };

  /**
   * @brief Platform clipboard. All calls come from a single thread.
   */
  class board_t {
  public:
    virtual ~board_t() = default;

    /**
     * @brief Counter that changes whenever the clipboard content changes. Must be cheap.
     *
     * @return Current change counter.
     */
    virtual std::int64_t change_count() = 0;

    /**
     * @brief Read the first clipboard item in every supported representation.
     *
     * @return Read outcome.
     */
    virtual read_result_t read() = 0;

    /**
     * @brief Replace the clipboard content.
     *
     * @param clip Content to write.
     * @return True on success.
     */
    virtual bool write(const clip_t &clip) = 0;

    /**
     * @brief Describe the platform's clipboard access policy for logs. Called from any thread.
     *
     * @return Free-form description, empty when there is nothing to report.
     */
    virtual std::string describe_access() {
      return {};
    }

    /**
     * @brief Start reporting changes, on platforms that announce them.
     *
     * The change counter is then checked only after a report. Without support it is polled.
     *
     * @param changed Called from any thread when the change counter may have moved.
     * @return True when changes are reported until stop_watching().
     */
    virtual bool start_watching([[maybe_unused]] std::function<void()> changed) {
      return false;
    }

    /**
     * @brief Stop reporting changes. No callback runs after this returns.
     */
    virtual void stop_watching() {
    }
  };

  /**
   * @brief Echo- and loop-suppression state for one platform clipboard.
   *
   * Each side records the change counter produced by its own write and ignores that change, and
   * keeps the hash of the content it last sent or applied so the same content is never sent back.
   * A local change waits a short settle delay before it is read; while it is pending, clips from
   * the peer are not applied, so the most recent copy wins.
   */
  class sync_state_t {
  public:
    /**
     * @brief Result of capture().
     */
    struct capture_t {
      bool retry = false;  ///< The clipboard was empty; call capture(true) again after a short delay.
      std::optional<clip_t> clip;  ///< Content to send to peers.
    };

    /**
     * @brief Bind the state to a platform clipboard.
     *
     * @param board Platform clipboard; must outlive this object.
     * @param max_bytes Largest clip that is sent.
     */
    explicit sync_state_t(board_t &board, std::size_t max_bytes = MAX_CLIP_BYTES);

    /**
     * @brief Start watching from the current content. Changes made before this call are not sent.
     */
    void activate();

    /**
     * @brief Check for a local change.
     *
     * @return True when a new local change was seen and capture() should run after the settle delay.
     */
    bool poll();

    /**
     * @brief Read a pending local change.
     *
     * @param retried True on the second attempt after an empty read.
     * @return What to do next.
     */
    capture_t capture(bool retried);

    /**
     * @brief Apply a clip from a peer.
     *
     * @param clip Content to write.
     * @param force Apply even when a local change is pending (used for one-shot requests).
     * @return Result for the ACK.
     */
    ack_e apply(const clip_t &clip, bool force = false);

    /**
     * @brief Whether a local change is waiting for capture().
     *
     * @return True while a capture is scheduled.
     */
    bool capture_pending() const {
      return pending;
    }

  private:
    board_t &board;  ///< Platform clipboard.
    std::size_t max_bytes;  ///< Largest clip that is sent.
    std::int64_t last_seen = -1;  ///< Change counter last observed.
    std::int64_t own_write = -1;  ///< Change counter produced by the last write of a peer's clip.
    std::optional<crypto::sha256_t> last_hash;  ///< Content last sent or applied.
    bool pending = false;  ///< A local change is waiting for capture().
    std::uint64_t next_id;  ///< Identifier for the next clip sent.
  };

  using policy_t = push_channel::policy_t;  ///< Decides which clients may use the clipboard.

  /**
   * @brief Timing of the clipboard service. Tests shorten these.
   */
  struct timing_t {
    std::chrono::milliseconds poll_interval {250};  ///< How often the local change counter is checked while a channel is open and the platform does not report changes.
    std::chrono::milliseconds settle_delay {40};  ///< Wait after a local change before reading it.
    std::chrono::milliseconds empty_retry_delay {150};  ///< Wait before reading again when the clipboard was empty.
    std::chrono::milliseconds check_interval {5000};  ///< How often each channel re-checks its authorization and liveness.
    std::chrono::milliseconds silence_timeout {45000};  ///< A channel that receives nothing for this long is closed.
  };

  using access_e = push_channel::access_e;  ///< Access decision for a client certificate.

  class session_t;

  /**
   * @brief Clipboard sharing service: one platform clipboard, any number of push channels.
   *
   * Platform clipboard access happens on the service's own thread. The clipboard is watched only
   * while at least one channel is open, so the service costs nothing while no client is connected.
   * Platforms that report changes are not polled.
   */
  class service_t: public std::enable_shared_from_this<service_t> {
  public:
    /**
     * @brief Create the service. Call start() before use.
     *
     * @param board Platform clipboard, or nullptr when the platform has none.
     * @param policy Access policy.
     * @param timing Poll, settle and timeout intervals.
     */
    service_t(std::unique_ptr<board_t> board, policy_t policy, timing_t timing = {});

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
     * @brief Stop the worker thread and close every channel. Call before the owning io_context is destroyed.
     */
    void stop();

    /**
     * @brief Decide whether a client may use the clipboard.
     *
     * @param cert_pem Client certificate in PEM form.
     * @param client_name Receives the paired client's name when it is authorized.
     * @return Access decision.
     */
    access_e check_access(const std::string &cert_pem, std::string *client_name = nullptr) const;

    /**
     * @brief Take over a connection whose request asked to upgrade to the push channel.
     *
     * Answers `101 Switching Protocols` and starts the channel, or writes an HTTP error and closes.
     *
     * @param socket TLS stream of the connection; ownership is taken.
     * @param path Request path.
     * @param upgrade Value of the request's Upgrade header.
     */
    void accept_upgrade(std::unique_ptr<nvhttp::SunshineHTTPS> &socket, const std::string &path, const std::string &upgrade);

    /**
     * @brief Read the clipboard as text (for one-shot requests).
     *
     * @return The text, an empty string when there is none, or nothing on failure.
     */
    std::optional<std::string> read_text();

    /**
     * @brief Put text on the clipboard (for one-shot requests) and forward it to open channels.
     *
     * @param text UTF-8 text.
     * @return True when the text was written or was already there.
     */
    bool write_text(std::string text);

    /**
     * @brief Number of open push channels.
     *
     * @return Channel count.
     */
    std::size_t session_count() const;

    /**
     * @brief Whether the platform has a clipboard implementation.
     *
     * @return True when clipboard sharing can work here.
     */
    bool supported() const {
      return board != nullptr;
    }

  private:
    friend class session_t;

    /**
     * @brief Run a task on the worker thread.
     *
     * @param task Work that may access the platform clipboard.
     * @return False when the service is stopping and the task was dropped.
     */
    bool post(std::function<void()> task);

    /**
     * @brief Worker thread body.
     */
    void run();

    /**
     * @brief Ask the platform to report changes, and start watching from the current content. Runs on the worker.
     */
    void watch();

    /**
     * @brief Stop the platform's change reports. Runs on the worker.
     */
    void unwatch();

    /**
     * @brief Have the worker check the change counter now.
     */
    void check_soon();

    /**
     * @brief Called on the worker when a local change has been captured.
     *
     * @param clip Content to send.
     * @param except Channel that must not receive it (the one it came from), or nullptr.
     */
    void broadcast(const clip_t &clip, const session_t *except);

    /**
     * @brief Register an authenticated channel; replaces an older channel of the same client.
     *
     * @param session Channel to add.
     * @return False when the service is stopping or full.
     */
    bool add_session(const std::shared_ptr<session_t> &session);

    /**
     * @brief Unregister a closed channel.
     *
     * @param session Channel to remove.
     */
    void remove_session(const session_t *session);

    /**
     * @brief Apply a clip received on a channel; the ACK is sent back on that channel.
     *
     * @param clip Received content.
     * @param from Channel it arrived on.
     */
    void apply_from(clip_t clip, const std::weak_ptr<session_t> &from);

    std::unique_ptr<board_t> board;  ///< Platform clipboard, or nullptr.
    policy_t policy;  ///< Access policy.
    timing_t timing;  ///< Intervals.
    std::optional<sync_state_t> state;  ///< Loop suppression; used on the worker thread only.
    bool watching = false;  ///< The platform reports changes, so nothing is polled; used on the worker thread only.

    mutable std::mutex mutex;  ///< Guards everything below.
    std::condition_variable cv;  ///< Wakes the worker.
    std::deque<std::function<void()>> tasks;  ///< Work for the worker thread.
    std::vector<std::weak_ptr<session_t>> sessions;  ///< Open channels.
    bool active = false;  ///< The clipboard is watched (at least one channel is open).
    bool changed = false;  ///< The platform reported a change that was not checked yet.
    bool stopping = false;  ///< stop() was called.
    bool started = false;  ///< start() was called.
    std::thread worker;  ///< Thread that owns the platform clipboard.
  };
}  // namespace clipboard
