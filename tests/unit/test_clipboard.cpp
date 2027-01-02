/**
 * @file tests/unit/test_clipboard.cpp
 * @brief Test clipboard sharing: wire format, loop suppression, and the push channel on the HTTPS port.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

// local includes
#include <src/clipboard.h>
#include <src/config.h>
#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/rtsp.h>

namespace {
  using namespace std::chrono_literals;
  using clipboard::ack_e;
  using clipboard::clip_t;
  using clipboard::format_e;
  using clipboard::read_result_t;

  /**
   * @brief Build a clip from format and data pairs.
   *
   * @param items Representations.
   * @return Clip with the given content.
   */
  clip_t make_clip(std::initializer_list<std::pair<format_e, std::string>> items) {
    clip_t clip;
    for (const auto &[format, data] : items) {
      clip.set(format, data);
    }
    return clip;
  }

  /**
   * @brief In-memory clipboard. Thread-safe so tests can act as the local user while the service runs.
   */
  class fake_board_t: public clipboard::board_t {
  public:
    std::int64_t change_count() override {
      std::lock_guard lg {mutex};
      ++checks;
      return count;
    }

    bool start_watching(std::function<void()> changed) override {
      std::lock_guard lg {mutex};
      if (reports_changes) {
        report = std::move(changed);
      }
      return reports_changes;
    }

    void stop_watching() override {
      std::lock_guard lg {mutex};
      report = nullptr;
    }

    read_result_t read() override {
      std::lock_guard lg {mutex};
      ++reads;
      return content;
    }

    bool write(const clip_t &clip) override {
      std::lock_guard lg {mutex};
      if (fail_writes) {
        return false;
      }
      written.push_back(clip);
      content = {read_result_t::status_e::ok, clip};
      ++count;
      return true;
    }

    std::string describe_access() override {
      return "fake access";
    }

    /**
     * @brief Simulate a copy made by a local app.
     *
     * @param clip New content.
     */
    void copy(const clip_t &clip) {
      std::function<void()> changed;
      {
        std::lock_guard lg {mutex};
        content = {read_result_t::status_e::ok, clip};
        ++count;
        changed = report;
      }
      if (changed) {
        changed();
      }
    }

    /**
     * @brief Copy without telling the service, as if Windows lost the message.
     *
     * @param clip New content.
     */
    void copy_unreported(const clip_t &clip) {
      std::lock_guard lg {mutex};
      content = {read_result_t::status_e::ok, clip};
      ++count;
    }

    /**
     * @brief Number of change_count() calls so far.
     *
     * @return Call count.
     */
    int check_count() {
      std::lock_guard lg {mutex};
      return checks;
    }

    /**
     * @brief Whether the service asked for reports.
     *
     * @return True between start_watching() and stop_watching().
     */
    bool watched() {
      std::lock_guard lg {mutex};
      return report != nullptr;
    }

    /**
     * @brief Simulate a change with a specific read outcome.
     *
     * @param status Outcome of the next read.
     */
    void change(read_result_t::status_e status) {
      std::lock_guard lg {mutex};
      content = {status, {}};
      ++count;
    }

    /**
     * @brief Snapshot of the clips written so far.
     *
     * @return Written clips.
     */
    std::vector<clip_t> writes() {
      std::lock_guard lg {mutex};
      return written;
    }

    std::mutex mutex;  ///< Guards all fields.
    std::int64_t count = 1;  ///< Change counter.
    read_result_t content;  ///< What read() returns.
    std::vector<clip_t> written;  ///< Clips written by the service.
    bool fail_writes = false;  ///< Make write() fail.
    int reads = 0;  ///< Number of read() calls.
    int checks = 0;  ///< Number of change_count() calls.
    std::atomic<bool> reports_changes {false};  ///< Act like a platform that announces changes.
    std::function<void()> report;  ///< Callback of the service while it watches.
  };

  TEST(ClipboardWireTest, EncodesAndDecodesClips) {
    auto clip = make_clip({{format_e::html, "<b>x</b>"}, {format_e::text, "x\ny"}, {format_e::png, std::string {"\x89PNG\0\1", 6}}});
    clip.id = 0x0102030405060708ull;
    clip.concealed = true;
    auto body = clipboard::encode_clip(clip);
    ASSERT_EQ(body.size(), 10u + 3 * 5 + clip.total_bytes());
    EXPECT_EQ(body.substr(0, 10), std::string("\x01\x02\x03\x04\x05\x06\x07\x08\x01\x03", 10));
    // Items are sorted by format.
    EXPECT_EQ(body[10], static_cast<char>(format_e::text));

    auto decoded = clipboard::decode_clip(body);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->id, clip.id);
    EXPECT_TRUE(decoded->concealed);
    ASSERT_EQ(decoded->items.size(), 3u);
    EXPECT_EQ(*decoded->get(format_e::text), "x\ny");
    EXPECT_EQ(*decoded->get(format_e::png), std::string("\x89PNG\0\1", 6));
    EXPECT_EQ(*decoded->get(format_e::html), "<b>x</b>");
    EXPECT_EQ(decoded->get(format_e::rtf), nullptr);
    EXPECT_EQ(decoded->hash(), clip.hash());
  }

  TEST(ClipboardWireTest, SkipsUnknownFormatsAndRejectsTruncatedBodies) {
    std::string body("\0\0\0\0\0\0\0\x07\0\x02", 10);
    body += std::string("\x09\0\0\0\x02zz", 7);
    body += std::string("\x01\0\0\0\x02hi", 7);
    auto decoded = clipboard::decode_clip(body);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->id, 7u);
    EXPECT_FALSE(decoded->concealed);
    ASSERT_EQ(decoded->items.size(), 1u);
    EXPECT_EQ(*decoded->get(format_e::text), "hi");

    EXPECT_FALSE(clipboard::decode_clip(body.substr(0, body.size() - 1)));
    EXPECT_FALSE(clipboard::decode_clip(body.substr(0, 12)));
    EXPECT_FALSE(clipboard::decode_clip(body.substr(0, 9)));
    EXPECT_FALSE(clipboard::decode_clip(""));
  }

  TEST(ClipboardWireTest, BuildsAndParsesFrames) {
    auto frame = clipboard::make_frame(clipboard::frame_e::ping, "12345678");
    EXPECT_EQ(frame, std::string("\0\0\0\x09\x05"
                                 "12345678",
                                 13));
    auto header = clipboard::parse_frame_header(std::string_view {frame}.substr(0, 5), 100);
    ASSERT_TRUE(header);
    EXPECT_EQ(header->type, 5);
    EXPECT_EQ(header->body_size, 8u);

    EXPECT_FALSE(clipboard::parse_frame_header(std::string_view {frame}.substr(0, 5), 7));
    EXPECT_FALSE(clipboard::parse_frame_header(std::string("\0\0\0\0\x05", 5), 100));
    EXPECT_FALSE(clipboard::parse_frame_header(std::string("\0\0\0", 3), 100));

    EXPECT_EQ(clipboard::encode_ack(0x10, ack_e::skipped), std::string("\0\0\0\0\0\0\0\x10\x02", 9));
  }

  TEST(ClipboardWireTest, DescribesClipsWithoutContent) {
    auto clip = make_clip({{format_e::rtf, std::string(2048, 'r')}, {format_e::text, "secret"}});
    clip.concealed = true;
    EXPECT_EQ(clip.summary(), "text 6 B, rtf 2.0 KB [concealed]");
    EXPECT_EQ(clipboard::format_bytes(3u << 20), "3.0 MB");
    EXPECT_EQ(clipboard::format_name(static_cast<format_e>(9)), "unknown");
    EXPECT_EQ(clip.total_bytes(), 2054u);

    clip.set(format_e::text, "other");
    EXPECT_EQ(clip.items.size(), 2u);
    EXPECT_EQ(*clip.get(format_e::text), "other");

    auto same = clip;
    same.id = 99;
    same.concealed = false;
    EXPECT_EQ(same.hash(), clip.hash());
  }

  TEST(ClipboardSyncStateTest, SendsLocalChangesOnceAndIgnoresItsOwnWrites) {
    fake_board_t board;
    clipboard::sync_state_t state {board};
    board.copy(make_clip({{format_e::text, "before"}}));
    state.activate();
    // Content present before activation is not sent.
    EXPECT_FALSE(state.poll());

    board.copy(make_clip({{format_e::text, "one"}}));
    ASSERT_TRUE(state.poll());
    EXPECT_TRUE(state.capture_pending());
    // Further changes during the settle delay are folded into the pending capture.
    board.copy(make_clip({{format_e::text, "two"}}));
    EXPECT_FALSE(state.poll());
    auto result = state.capture(false);
    EXPECT_FALSE(result.retry);
    ASSERT_TRUE(result.clip);
    EXPECT_EQ(*result.clip->get(format_e::text), "two");
    auto first_id = result.clip->id;

    // A peer's clip is applied, and the change it causes is not sent back.
    EXPECT_EQ(state.apply(make_clip({{format_e::text, "peer"}})), ack_e::applied);
    EXPECT_FALSE(state.poll());
    EXPECT_EQ(state.apply(make_clip({{format_e::text, "peer"}})), ack_e::already_present);

    // The same content copied again locally is not resent.
    board.copy(make_clip({{format_e::text, "peer"}}));
    ASSERT_TRUE(state.poll());
    EXPECT_FALSE(state.capture(false).clip);

    board.copy(make_clip({{format_e::text, "three"}}));
    ASSERT_TRUE(state.poll());
    result = state.capture(false);
    ASSERT_TRUE(result.clip);
    EXPECT_EQ(result.clip->id, first_id + 1);
  }

  TEST(ClipboardSyncStateTest, RetriesEmptyReadsOnceAndDropsIgnoredOrOversizedContent) {
    fake_board_t board;
    clipboard::sync_state_t state {board, 8};
    state.activate();

    board.change(read_result_t::status_e::empty);
    ASSERT_TRUE(state.poll());
    auto result = state.capture(false);
    EXPECT_TRUE(result.retry);
    EXPECT_TRUE(state.capture_pending());
    result = state.capture(true);
    EXPECT_FALSE(result.retry);
    EXPECT_FALSE(result.clip);

    board.change(read_result_t::status_e::ignored);
    ASSERT_TRUE(state.poll());
    EXPECT_FALSE(state.capture(false).clip);

    board.change(read_result_t::status_e::ok);
    ASSERT_TRUE(state.poll());
    EXPECT_FALSE(state.capture(false).clip);

    board.copy(make_clip({{format_e::text, "123456789"}}));
    ASSERT_TRUE(state.poll());
    EXPECT_FALSE(state.capture(false).clip);
  }

  TEST(ClipboardSyncStateTest, KeepsANewerLocalCopyOverAPeerClip) {
    fake_board_t board;
    clipboard::sync_state_t state {board};
    state.activate();

    board.copy(make_clip({{format_e::text, "local"}}));
    // Not polled yet: the change counter moved.
    EXPECT_EQ(state.apply(make_clip({{format_e::text, "peer"}})), ack_e::skipped);
    ASSERT_TRUE(state.poll());
    // Polled, capture pending.
    EXPECT_EQ(state.apply(make_clip({{format_e::text, "peer"}})), ack_e::skipped);
    // One-shot requests override.
    EXPECT_EQ(state.apply(make_clip({{format_e::text, "forced"}}), true), ack_e::applied);
    EXPECT_FALSE(state.capture_pending());

    board.fail_writes = true;
    EXPECT_EQ(state.apply(make_clip({{format_e::text, "fails"}})), ack_e::failed);
    EXPECT_EQ(state.apply(clip_t {}), ack_e::failed);
  }

  /**
   * @brief Service-level tests with a fake clipboard and policy.
   */
  struct ClipboardServiceTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      auto fake = std::make_unique<fake_board_t>();
      board = fake.get();
      service = std::make_shared<clipboard::service_t>(std::move(fake), policy(), timing());
      service->start();
    }

    void TearDown() override {
      service->stop();
      service.reset();
      BaseTest::TearDown();
    }

    /**
     * @brief Policy driven by the fixture's flags.
     *
     * @return Policy.
     */
    clipboard::policy_t policy() {
      return {
        [this]() {
          return enabled.load();
        },
        [](const std::string &cert) -> std::optional<std::string> {
          if (cert == "paired") {
            return "phone"s;
          }
          return std::nullopt;
        },
        [this](const std::string &) {
          return streaming.load();
        },
      };
    }

    /**
     * @brief Short intervals for tests.
     *
     * @return Timing.
     */
    static clipboard::timing_t timing() {
      clipboard::timing_t t;
      t.poll_interval = 10ms;
      t.settle_delay = 5ms;
      t.empty_retry_delay = 10ms;
      t.check_interval = 50ms;
      t.silence_timeout = 2s;
      return t;
    }

    std::atomic<bool> enabled {true};  ///< Policy: sharing on.
    std::atomic<bool> streaming {true};  ///< Policy: client streams.
    fake_board_t *board = nullptr;  ///< Clipboard owned by the service.
    std::shared_ptr<clipboard::service_t> service;  ///< Service under test.
  };

  TEST_F(ClipboardServiceTest, DecidesAccessFromPolicy) {
    std::string name;
    EXPECT_EQ(service->check_access("paired", &name), clipboard::access_e::allowed);
    EXPECT_EQ(name, "phone");
    EXPECT_EQ(service->check_access("stranger"), clipboard::access_e::unauthorized);
    streaming = false;
    EXPECT_EQ(service->check_access("paired"), clipboard::access_e::not_streaming);
    enabled = false;
    EXPECT_EQ(service->check_access("paired"), clipboard::access_e::disabled);
    EXPECT_TRUE(service->supported());
    EXPECT_EQ(service->session_count(), 0u);

    clipboard::service_t unsupported {nullptr, policy()};
    enabled = true;
    EXPECT_FALSE(unsupported.supported());
    EXPECT_EQ(unsupported.check_access("paired"), clipboard::access_e::disabled);
    EXPECT_FALSE(unsupported.read_text());
    EXPECT_FALSE(unsupported.write_text("x"));
  }

  TEST_F(ClipboardServiceTest, ReadsAndWritesTextForOneShotRequests) {
    EXPECT_EQ(service->read_text(), "");
    ASSERT_TRUE(service->write_text("hello"));
    ASSERT_EQ(board->writes().size(), 1u);
    EXPECT_EQ(*board->writes()[0].get(format_e::text), "hello");
    EXPECT_EQ(service->read_text(), "hello");
    // Same text again is already there.
    EXPECT_TRUE(service->write_text("hello"));
    EXPECT_EQ(board->writes().size(), 1u);
    board->copy(make_clip({{format_e::png, "img"}}));
    EXPECT_EQ(service->read_text(), "");
    board->fail_writes = true;
    EXPECT_FALSE(service->write_text("nope"));

    service->stop();
    EXPECT_FALSE(service->read_text());
    EXPECT_FALSE(service->write_text("after stop"));
  }

  /**
   * @brief A TLS client for the push channel, with timeouts.
   */
  class channel_client_t {
  public:
    /**
     * @brief Connect and complete the TLS handshake with a client certificate.
     *
     * @param port Server port on 127.0.0.1.
     * @param creds Client certificate and key.
     */
    channel_client_t(unsigned short port, const crypto::creds_t &creds):
        ctx {make_context(creds)} {
      stream.lowest_layer().connect({boost::asio::ip::address_v4::loopback(), port});
      stream.handshake(boost::asio::ssl::stream_base::client);
    }

    /**
     * @brief Send raw bytes.
     *
     * @param data Bytes.
     */
    void write(const std::string &data) {
      boost::asio::write(stream, boost::asio::buffer(data));
    }

    /**
     * @brief Send a request and read the response head.
     *
     * @param request Full HTTP request.
     * @return Response status line and headers, or an empty string on timeout or error.
     */
    std::string request(const std::string &request) {
      write(request);
      bool done = false;
      boost::system::error_code error;
      boost::asio::async_read_until(stream, buffer, "\r\n\r\n", [&](const boost::system::error_code &ec, std::size_t) {
        error = ec;
        done = true;
      });
      run();
      if (!done || error) {
        return {};
      }
      auto data = buffer.data();
      std::string text(boost::asio::buffers_begin(data), boost::asio::buffers_end(data));
      auto end = text.find("\r\n\r\n") + 4;
      buffer.consume(end);
      return text.substr(0, end);
    }

    /**
     * @brief Ask for the push channel.
     *
     * @param protocol Upgrade protocol to request.
     * @return Response head.
     */
    std::string upgrade(std::string_view protocol = clipboard::UPGRADE_PROTOCOL) {
      return request("GET /actions/clipboard HTTP/1.1\r\nHost: test\r\nConnection: Upgrade\r\nUpgrade: "s + std::string {protocol} + "\r\n\r\n");
    }

    /**
     * @brief Read exactly some bytes.
     *
     * @param size Byte count.
     * @return The bytes, or nothing on timeout, error or EOF.
     */
    std::optional<std::string> read_exactly(std::size_t size) {
      if (buffer.size() < size) {
        bool done = false;
        boost::system::error_code error;
        boost::asio::async_read(stream, buffer, boost::asio::transfer_at_least(size - buffer.size()), [&](const boost::system::error_code &ec, std::size_t) {
          error = ec;
          done = true;
        });
        run();
        if (!done || (error && buffer.size() < size)) {
          return std::nullopt;
        }
      }
      auto data = buffer.data();
      std::string out(boost::asio::buffers_begin(data), boost::asio::buffers_begin(data) + (std::ptrdiff_t) size);
      buffer.consume(size);
      return out;
    }

    /**
     * @brief Read one frame.
     *
     * @return Frame type and body, or nothing on timeout, error or EOF.
     */
    std::optional<std::pair<std::uint8_t, std::string>> read_frame() {
      auto head = read_exactly(clipboard::FRAME_HEADER_SIZE);
      if (!head) {
        return std::nullopt;
      }
      auto header = clipboard::parse_frame_header(*head, clipboard::MAX_CLIP_BYTES + 65536);
      if (!header) {
        return std::nullopt;
      }
      auto body = read_exactly(header->body_size);
      if (!body) {
        return std::nullopt;
      }
      return std::make_pair(header->type, *body);
    }

    /**
     * @brief Read the response body that follows an error head.
     *
     * @return Remaining bytes until the server closes the connection.
     */
    std::string read_rest() {
      boost::system::error_code error;
      bool done = false;
      boost::asio::async_read(stream, buffer, boost::asio::transfer_all(), [&](const boost::system::error_code &ec, std::size_t) {
        error = ec;
        done = true;
      });
      run();
      auto data = buffer.data();
      return {boost::asio::buffers_begin(data), boost::asio::buffers_end(data)};
    }

  private:
    /**
     * @brief Build the client TLS settings. They must be complete before the stream is created.
     *
     * @param creds Client certificate and key.
     * @return TLS context.
     */
    static boost::asio::ssl::context make_context(const crypto::creds_t &creds) {
      boost::asio::ssl::context ctx {boost::asio::ssl::context::tls_client};
      ctx.use_certificate(boost::asio::buffer(creds.x509), boost::asio::ssl::context::pem);
      ctx.use_private_key(boost::asio::buffer(creds.pkey), boost::asio::ssl::context::pem);
      ctx.set_verify_mode(boost::asio::ssl::verify_none);
      return ctx;
    }

    /**
     * @brief Run the client's I/O for up to three seconds.
     */
    void run() {
      io.restart();
      io.run_for(3s);
      if (!io.stopped()) {
        stream.lowest_layer().cancel();
        io.restart();
        io.run_for(1s);
      }
    }

    boost::asio::io_context io;  ///< Client I/O.
    boost::asio::ssl::context ctx;  ///< Client TLS settings.
    boost::asio::ssl::stream<boost::asio::ip::tcp::socket> stream {io, ctx};  ///< Connection.
    boost::asio::streambuf buffer;  ///< Received, unconsumed bytes.
  };

  /**
   * @brief The push channel and one-shot endpoints on a real HTTPS listener with production client verification.
   */
  struct ClipboardChannelTest: ClipboardServiceTest {
    void SetUp() override {
      ClipboardServiceTest::SetUp();
      original_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
      config::sunshine.flags[config::flag::FRESH_STATE] = true;
      nvhttp::test_support::reset_client_state();

      // Replace the fixture's policy with the production authorization check.
      service->stop();
      auto fake = std::make_unique<fake_board_t>();
      board = fake.get();
      auto production_policy = policy();
      production_policy.authorize = [](const std::string &cert) {
        return nvhttp::authorized_client_name(cert);
      };
      service = std::make_shared<clipboard::service_t>(std::move(fake), production_policy, timing());
      service->start();

      paired = crypto::gen_creds("Sunshine clipboard test client", 2048);
      ASSERT_FALSE(nvhttp::test_support::add_client("laptop", paired.x509, true).empty());

      const auto server_creds = crypto::gen_creds("Sunshine clipboard test host", 2048);
      certificate_file = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "clipboard_cert.pem";
      private_key_file = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "clipboard_key.pem";
      std::ofstream {certificate_file} << server_creds.x509;
      std::ofstream {private_key_file} << server_creds.pkey;

      server = nvhttp::test_support::make_clipboard_https_server(certificate_file.string(), private_key_file.string(), handler_scope, service);
      server->io_service = std::make_shared<boost::asio::io_context>();
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      server->start([this](unsigned short assigned_port) {
        port = assigned_port;
      });
      server->io_service->poll();
      ASSERT_NE(port, 0);
      io_thread = std::thread([io = server->io_service]() {
        auto guard = boost::asio::make_work_guard(*io);
        io->run();
      });
    }

    void TearDown() override {
      service->stop();
      if (server) {
        server->stop();
        server->io_service->stop();
      }
      if (io_thread.joinable()) {
        io_thread.join();
      }
      server.reset();
      nvhttp::test_support::reset_clipboard_service();
      nvhttp::test_support::reset_client_state();
      config::sunshine.flags[config::flag::FRESH_STATE] = original_fresh_state;
      std::error_code cleanup_error;
      std::filesystem::remove(certificate_file, cleanup_error);
      std::filesystem::remove(private_key_file, cleanup_error);
      ClipboardServiceTest::TearDown();
    }

    /**
     * @brief Wait until a condition holds.
     *
     * @param condition Predicate.
     * @return True when it held within two seconds.
     */
    static bool eventually(const std::function<bool()> &condition) {
      for (int i = 0; i < 200; ++i) {
        if (condition()) {
          return true;
        }
        std::this_thread::sleep_for(10ms);
      }
      return condition();
    }

    crypto::creds_t paired;  ///< Paired client credentials.
    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< HTTPS listener.
    std::shared_ptr<SimpleWeb::ScopeRunner> handler_scope;  ///< Server callback guard.
    std::thread io_thread;  ///< Runs the server.
    unsigned short port = 0;  ///< Listener port.
    bool original_fresh_state = false;  ///< Restored after the test.
    std::filesystem::path certificate_file;  ///< Server certificate.
    std::filesystem::path private_key_file;  ///< Server key.
  };

  TEST_F(ClipboardChannelTest, PushesChangesBothWays) {
    channel_client_t client {port, paired};
    auto head = client.upgrade();
    ASSERT_TRUE(head.starts_with("HTTP/1.1 101 ")) << head;
    EXPECT_NE(head.find("Upgrade: sunshine-clipboard/1"), std::string::npos);
    ASSERT_TRUE(eventually([this]() {
      return service->session_count() == 1;
    }));

    // Ping is answered.
    client.write(clipboard::make_frame(clipboard::frame_e::ping, "abcdefgh"));
    auto frame = client.read_frame();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->first, static_cast<std::uint8_t>(clipboard::frame_e::pong));
    EXPECT_EQ(frame->second, "abcdefgh");

    // Host copy -> client.
    std::this_thread::sleep_for(30ms);
    board->copy(make_clip({{format_e::text, "from host"}, {format_e::html, "<i>from host</i>"}}));
    frame = client.read_frame();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->first, static_cast<std::uint8_t>(clipboard::frame_e::clip));
    auto clip = clipboard::decode_clip(frame->second);
    ASSERT_TRUE(clip);
    EXPECT_EQ(*clip->get(format_e::text), "from host");
    EXPECT_EQ(*clip->get(format_e::html), "<i>from host</i>");
    client.write(clipboard::make_frame(clipboard::frame_e::ack, clipboard::encode_ack(clip->id, ack_e::applied)));

    // Client copy -> host, acknowledged, and not echoed back.
    auto from_client = make_clip({{format_e::png, "png bytes"}});
    from_client.id = 42;
    from_client.concealed = true;
    client.write(clipboard::make_frame(clipboard::frame_e::clip, clipboard::encode_clip(from_client)));
    frame = client.read_frame();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->first, static_cast<std::uint8_t>(clipboard::frame_e::ack));
    EXPECT_EQ(frame->second, clipboard::encode_ack(42, ack_e::applied));
    auto writes = board->writes();
    ASSERT_EQ(writes.size(), 1u);
    EXPECT_EQ(*writes[0].get(format_e::png), "png bytes");
    EXPECT_TRUE(writes[0].concealed);

    // Unknown frame types and malformed clips are skipped without closing the channel.
    client.write(clipboard::make_frame(static_cast<clipboard::frame_e>(77), "x"));
    client.write(clipboard::make_frame(clipboard::frame_e::clip, "short"));
    client.write(clipboard::make_frame(clipboard::frame_e::ping, "again"));
    frame = client.read_frame();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->first, static_cast<std::uint8_t>(clipboard::frame_e::pong));
    EXPECT_EQ(frame->second, "again");

    // A one-shot write is forwarded to the open channel.
    ASSERT_TRUE(service->write_text("one-shot"));
    frame = client.read_frame();
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->first, static_cast<std::uint8_t>(clipboard::frame_e::clip));
    EXPECT_EQ(*clipboard::decode_clip(frame->second)->get(format_e::text), "one-shot");
  }

  TEST_F(ClipboardChannelTest, UsesChangeReportsInsteadOfPolling) {
    board->reports_changes = true;
    channel_client_t client {port, paired};
    ASSERT_TRUE(client.upgrade().starts_with("HTTP/1.1 101 "));
    ASSERT_TRUE(eventually([this]() {
      return board->watched();
    }));
    auto next_text = [&client]() -> std::string {
      auto frame = client.read_frame();
      if (!frame || frame->first != static_cast<std::uint8_t>(clipboard::frame_e::clip)) {
        return "no clip";
      }
      auto clip = clipboard::decode_clip(frame->second);
      return clip && clip->get(format_e::text) ? *clip->get(format_e::text) : "no text"s;
    };

    // Nothing looks at the clipboard while nothing changes. The poll interval of the tests is 10 ms.
    std::this_thread::sleep_for(50ms);
    const auto idle = board->check_count();
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(board->check_count(), idle);

    board->copy(make_clip({{format_e::text, "one"}}));
    EXPECT_EQ(next_text(), "one");
    // Two reports during one settle delay are one copy, and the newest content is sent.
    board->copy(make_clip({{format_e::text, "two"}}));
    board->copy(make_clip({{format_e::text, "three"}}));
    auto text = next_text();
    if (text == "two") {
      text = next_text();
    }
    EXPECT_EQ(text, "three");

    // A copy whose report was lost wins over a clip from the client, and is sent then.
    board->copy_unreported(make_clip({{format_e::text, "four"}}));
    auto clip = make_clip({{format_e::text, "from client"}});
    clip.id = 7;
    client.write(clipboard::make_frame(clipboard::frame_e::clip, clipboard::encode_clip(clip)));
    auto frame = client.read_frame();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->second, clipboard::encode_ack(7, ack_e::skipped));
    EXPECT_EQ(next_text(), "four");

    // Reports stop with the last channel.
    streaming = false;
    EXPECT_FALSE(client.read_frame());
    EXPECT_TRUE(eventually([this]() {
      return !board->watched();
    }));
  }

  TEST_F(ClipboardChannelTest, ClosesTheChannelWhenTheStreamEnds) {
    channel_client_t client {port, paired};
    ASSERT_TRUE(client.upgrade().starts_with("HTTP/1.1 101 "));
    ASSERT_TRUE(eventually([this]() {
      return service->session_count() == 1;
    }));
    streaming = false;
    EXPECT_FALSE(client.read_frame());
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
  }

  TEST_F(ClipboardChannelTest, ClosesTheChannelOnAnOversizedFrame) {
    channel_client_t client {port, paired};
    ASSERT_TRUE(client.upgrade().starts_with("HTTP/1.1 101 "));
    client.write(std::string("\x7f\0\0\0\x03", 5));
    EXPECT_FALSE(client.read_frame());
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
  }

  TEST_F(ClipboardChannelTest, ANewConnectionReplacesTheOldOne) {
    channel_client_t first {port, paired};
    ASSERT_TRUE(first.upgrade().starts_with("HTTP/1.1 101 "));
    channel_client_t second {port, paired};
    ASSERT_TRUE(second.upgrade().starts_with("HTTP/1.1 101 "));
    EXPECT_FALSE(first.read_frame());
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 1;
    }));
    second.write(clipboard::make_frame(clipboard::frame_e::ping, "alive"));
    auto frame = second.read_frame();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->second, "alive");
  }

  TEST_F(ClipboardChannelTest, RefusesClientsThatMayNotSync) {
    {
      channel_client_t client {port, paired};
      auto head = client.upgrade("websocket");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 400 ")) << head;
    }
    {
      channel_client_t client {port, paired};
      auto head = client.request("GET /elsewhere HTTP/1.1\r\nHost: test\r\nUpgrade: sunshine-clipboard/1\r\n\r\n");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 404 ")) << head;
    }
    streaming = false;
    {
      channel_client_t client {port, paired};
      auto head = client.upgrade();
      EXPECT_TRUE(head.starts_with("HTTP/1.1 409 ")) << head;
      EXPECT_EQ(client.read_rest(), "client is not streaming");
    }
    enabled = false;
    {
      channel_client_t client {port, paired};
      EXPECT_TRUE(client.upgrade().starts_with("HTTP/1.1 403 "));
    }
    enabled = true;
    streaming = true;
    {
      // Not paired: the TLS layer's verification answers before the upgrade is considered.
      channel_client_t client {port, crypto::gen_creds("Sunshine clipboard stranger", 2048)};
      auto head = client.upgrade();
      EXPECT_FALSE(head.starts_with("HTTP/1.1 101 ")) << head;
      EXPECT_NE(client.read_rest().find("status_code=\"401\""), std::string::npos);
    }
    EXPECT_EQ(service->session_count(), 0u);
  }

  TEST_F(ClipboardChannelTest, ServesApolloCompatibleTextRequests) {
    board->copy(make_clip({{format_e::text, "host text"}}));
    {
      channel_client_t client {port, paired};
      auto head = client.request("GET /actions/clipboard?type=text HTTP/1.1\r\nHost: test\r\n\r\n");
      ASSERT_TRUE(head.starts_with("HTTP/1.1 200 ")) << head;
      EXPECT_NE(head.find("text/plain"), std::string::npos);
      EXPECT_EQ(client.read_exactly(9), "host text");
    }
    {
      channel_client_t client {port, paired};
      auto head = client.request("POST /actions/clipboard?type=text HTTP/1.1\r\nHost: test\r\nContent-Length: 6\r\n\r\nclient");
      ASSERT_TRUE(head.starts_with("HTTP/1.1 200 ")) << head;
      auto writes = board->writes();
      ASSERT_EQ(writes.size(), 1u);
      EXPECT_EQ(*writes[0].get(format_e::text), "client");
    }
    {
      channel_client_t client {port, paired};
      auto head = client.request("GET /actions/clipboard?type=image HTTP/1.1\r\nHost: test\r\n\r\n");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 400 ")) << head;
    }
    {
      channel_client_t client {port, paired};
      auto head = client.request("POST /actions/clipboard?type=file HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\nx");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 400 ")) << head;
    }
    board->fail_writes = true;
    {
      channel_client_t client {port, paired};
      auto head = client.request("POST /actions/clipboard HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\n\r\nfail");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 500 ")) << head;
    }
    streaming = false;
    {
      channel_client_t client {port, paired};
      auto head = client.request("GET /actions/clipboard?type=text HTTP/1.1\r\nHost: test\r\n\r\n");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 403 ")) << head;
    }
    enabled = false;
    {
      channel_client_t client {port, paired};
      auto head = client.request("POST /actions/clipboard?type=text HTTP/1.1\r\nHost: test\r\nContent-Length: 1\r\n\r\nx");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 401 ")) << head;
    }
  }

  TEST(ClipboardAuthorizationTest, NamesOnlyPairedEnabledClients) {
    const auto original_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
    config::sunshine.flags[config::flag::FRESH_STATE] = true;
    nvhttp::test_support::reset_client_state();
    const auto paired = crypto::gen_creds("Sunshine clipboard paired", 2048);
    const auto disabled = crypto::gen_creds("Sunshine clipboard disabled", 2048);
    const auto stranger = crypto::gen_creds("Sunshine clipboard stranger", 2048);
    ASSERT_FALSE(nvhttp::test_support::add_client("tablet", paired.x509, true).empty());
    ASSERT_FALSE(nvhttp::test_support::add_client("old phone", disabled.x509, false).empty());

    EXPECT_EQ(nvhttp::authorized_client_name(paired.x509), "tablet");
    EXPECT_FALSE(nvhttp::authorized_client_name(disabled.x509));
    EXPECT_FALSE(nvhttp::authorized_client_name(stranger.x509));
    EXPECT_FALSE(nvhttp::authorized_client_name("not a certificate"));

    nvhttp::test_support::reset_client_state();
    config::sunshine.flags[config::flag::FRESH_STATE] = original_fresh_state;
  }

  TEST(ClipboardStreamCheckTest, NoSessionMeansNotStreaming) {
    EXPECT_FALSE(rtsp_stream::has_active_session_for_cert(""));
    EXPECT_FALSE(rtsp_stream::has_active_session_for_cert("-----BEGIN CERTIFICATE-----"));
  }
}  // namespace
