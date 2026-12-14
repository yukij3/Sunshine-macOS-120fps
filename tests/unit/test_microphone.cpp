/**
 * @file tests/unit/test_microphone.cpp
 * @brief Test microphone passthrough: wire format, hello validation, sample conversion, jitter buffer, and the channel
 * on the HTTPS port.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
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
#include <src/microphone.h>
#include <src/nvhttp.h>
#include <src/platform/common.h>

namespace {
  using namespace std::chrono_literals;
  using namespace std::string_literals;
  using microphone::frame_e;
  using microphone::jitter_buffer_t;

  /**
   * @brief Type byte of a frame type.
   *
   * @param type Frame type.
   * @return Raw value.
   */
  std::uint8_t raw(frame_e type) {
    return static_cast<std::uint8_t>(type);
  }

  /**
   * @brief Encode samples as s16le.
   *
   * @param samples Samples.
   * @return PCM bytes.
   */
  std::string pcm(const std::vector<std::int16_t> &samples) {
    std::string out;
    for (auto sample : samples) {
      const auto value = static_cast<std::uint16_t>(sample);
      out.push_back(static_cast<char>(value & 0xFF));
      out.push_back(static_cast<char>(value >> 8));
    }
    return out;
  }

  /**
   * @brief A ramp of float samples 1, 2, 3, ... so tests can see which samples came out.
   *
   * @param first First value.
   * @param count Sample count.
   * @return Samples.
   */
  std::vector<float> ramp(int first, std::size_t count) {
    std::vector<float> out(count);
    for (std::size_t i = 0; i < count; ++i) {
      out[i] = static_cast<float>(first + static_cast<int>(i));
    }
    return out;
  }

  TEST(MicrophoneWireTest, BuildsAndParsesFrames) {
    auto frame = microphone::make_frame(frame_e::audio, "abcd");
    ASSERT_EQ(frame.size(), 9u);
    EXPECT_EQ(frame.substr(0, 5), std::string("\0\0\0\x05\x04", 5));
    EXPECT_EQ(frame.substr(5), "abcd");
    auto header = push_channel::parse_frame_header(frame.substr(0, 5), microphone::MAX_BODY_BYTES);
    ASSERT_TRUE(header);
    EXPECT_EQ(header->type, raw(frame_e::audio));
    EXPECT_EQ(header->body_size, 4u);

    // Empty bodies (start, stop) are valid.
    auto start = microphone::make_frame(frame_e::start);
    EXPECT_EQ(start, std::string("\0\0\0\x01\x02", 5));
    header = push_channel::parse_frame_header(start, microphone::MAX_BODY_BYTES);
    ASSERT_TRUE(header);
    EXPECT_EQ(header->body_size, 0u);

    // Unknown types parse; receivers skip them.
    header = push_channel::parse_frame_header(std::string("\0\0\0\x01\x63", 5), microphone::MAX_BODY_BYTES);
    ASSERT_TRUE(header);
    EXPECT_EQ(header->type, 0x63);

    // 64 KB of body is the limit; one more byte, a zero length or a short header is refused.
    EXPECT_TRUE(push_channel::parse_frame_header(std::string("\0\x01\0\x01\x04", 5), microphone::MAX_BODY_BYTES));
    EXPECT_FALSE(push_channel::parse_frame_header(std::string("\0\x01\0\x02\x04", 5), microphone::MAX_BODY_BYTES));
    EXPECT_FALSE(push_channel::parse_frame_header(std::string("\x7f\0\0\0\x04", 5), microphone::MAX_BODY_BYTES));
    EXPECT_FALSE(push_channel::parse_frame_header(std::string("\0\0\0\0\x04", 5), microphone::MAX_BODY_BYTES));
    EXPECT_FALSE(push_channel::parse_frame_header(std::string("\0\0\0", 3), microphone::MAX_BODY_BYTES));
  }

  TEST(MicrophoneWireTest, KeepsTheProtocolNumbering) {
    EXPECT_EQ(raw(frame_e::hello), 1);
    EXPECT_EQ(raw(frame_e::start), 2);
    EXPECT_EQ(raw(frame_e::stop), 3);
    EXPECT_EQ(raw(frame_e::audio), 4);
    EXPECT_EQ(raw(frame_e::error), 5);
    EXPECT_EQ(raw(frame_e::ping), 6);
    EXPECT_EQ(raw(frame_e::pong), 7);
    EXPECT_EQ(microphone::UPGRADE_PROTOCOL, "sunshine-microphone/1");
    EXPECT_EQ(microphone::RESOURCE_PATH, "/actions/microphone");
    EXPECT_EQ(microphone::MAX_BODY_BYTES, 65536u);
  }

  TEST(MicrophoneHelloTest, AcceptsMono48kS16le) {
    std::string error;
    auto hello = microphone::parse_hello(R"({"rate":48000,"channels":1,"format":"s16le","frame_ms":10,"client":"companion 1.2"})", error);
    ASSERT_TRUE(hello) << error;
    EXPECT_EQ(hello->rate, 48000u);
    EXPECT_EQ(hello->channels, 1u);
    EXPECT_EQ(hello->format, "s16le");
    EXPECT_EQ(hello->frame_ms, 10u);
    EXPECT_EQ(hello->client, "companion 1.2");

    // frame_ms and client are informational; unknown keys are ignored.
    hello = microphone::parse_hello(R"({"format":"s16le","channels":1,"rate":48000,"extra":[1,2]})", error);
    ASSERT_TRUE(hello) << error;
    EXPECT_EQ(hello->frame_ms, 0u);
    EXPECT_TRUE(hello->client.empty());
  }

  TEST(MicrophoneHelloTest, RejectsOtherFormatsAndGarbage) {
    const char *bad[] = {
      R"({"rate":44100,"channels":1,"format":"s16le"})",
      R"({"rate":48000,"channels":2,"format":"s16le"})",
      R"({"rate":48000,"channels":1,"format":"f32le"})",
      R"({"rate":"48000","channels":1,"format":"s16le"})",
      R"({"rate":-48000,"channels":1,"format":"s16le"})",
      R"({"rate":48000.5,"channels":1,"format":"s16le"})",
      R"({"channels":1,"format":"s16le"})",
      R"([48000,1,"s16le"])",
      R"("hello")",
      "not json",
      "",
    };
    for (const char *body : bad) {
      std::string error;
      EXPECT_FALSE(microphone::parse_hello(body, error)) << body;
      EXPECT_FALSE(error.empty()) << body;
    }
    std::string error;
    microphone::parse_hello(R"({"rate":44100,"channels":2,"format":"f32le"})", error);
    EXPECT_NE(error.find("rate 44100"), std::string::npos) << error;
    EXPECT_NE(error.find("channels 2"), std::string::npos) << error;
    EXPECT_NE(error.find("f32le"), std::string::npos) << error;
  }

  TEST(MicrophoneConversionTest, ConvertsS16leToFloat) {
    auto bytes = pcm({0, 1, -1, 16384, -16384, 32767, -32768});
    std::vector<float> out(7, 99.0f);
    microphone::s16le_to_float(bytes, out.data());
    EXPECT_FLOAT_EQ(out[0], 0.0f);
    EXPECT_FLOAT_EQ(out[1], 1.0f / 32768.0f);
    EXPECT_FLOAT_EQ(out[2], -1.0f / 32768.0f);
    EXPECT_FLOAT_EQ(out[3], 0.5f);
    EXPECT_FLOAT_EQ(out[4], -0.5f);
    EXPECT_FLOAT_EQ(out[5], 32767.0f / 32768.0f);
    EXPECT_FLOAT_EQ(out[6], -1.0f);

    // A trailing odd byte is ignored, and nothing past count is written.
    std::vector<float> two(3, 99.0f);
    microphone::s16le_to_float(pcm({256, 512}) + "\x01", two.data());
    EXPECT_FLOAT_EQ(two[0], 256.0f / 32768.0f);
    EXPECT_FLOAT_EQ(two[1], 512.0f / 32768.0f);
    EXPECT_FLOAT_EQ(two[2], 99.0f);
  }

  TEST(MicrophoneJitterBufferTest, OutputsSilenceUntilPrimed) {
    jitter_buffer_t buffer {64, 8, 32, 1000};
    std::vector<float> out(4, 99.0f);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, std::vector<float>(4, 0.0f));
    EXPECT_FALSE(buffer.playing());

    auto in = ramp(1, 7);
    EXPECT_EQ(buffer.write(in.data(), in.size()), 7u);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, std::vector<float>(4, 0.0f));
    EXPECT_EQ(buffer.buffered(), 7u);

    in = ramp(8, 1);
    buffer.write(in.data(), in.size());
    buffer.read(out.data(), out.size());
    EXPECT_TRUE(buffer.playing());
    EXPECT_EQ(out, ramp(1, 4));
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(5, 4));
    EXPECT_EQ(buffer.buffered(), 0u);
    EXPECT_EQ(buffer.take_stats().underruns, 0u);
  }

  TEST(MicrophoneJitterBufferTest, PlaysWhatIsLeftThenPrimesAgainOnUnderflow) {
    jitter_buffer_t buffer {64, 4, 32, 1000};
    auto in = ramp(1, 6);
    buffer.write(in.data(), in.size());
    std::vector<float> out(4);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(1, 4));

    // Two samples left for four wanted: those two, then silence, and priming starts over.
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, (std::vector<float> {5, 6, 0, 0}));
    EXPECT_FALSE(buffer.playing());
    in = ramp(7, 3);
    buffer.write(in.data(), in.size());
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, std::vector<float>(4, 0.0f));
    in = ramp(10, 1);
    buffer.write(in.data(), in.size());
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(7, 4));
    auto stats = buffer.take_stats();
    EXPECT_EQ(stats.underruns, 1u);
    EXPECT_EQ(stats.dropped, 0u);
    // Counters reset after they are taken.
    EXPECT_EQ(buffer.take_stats().underruns, 0u);
  }

  TEST(MicrophoneJitterBufferTest, DropsTheOldestDownToThePrimeLevelWhenTooFull) {
    jitter_buffer_t buffer {64, 4, 10, 1000};
    auto in = ramp(1, 4);
    buffer.write(in.data(), in.size());
    std::vector<float> out(2);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(1, 2));

    // A burst: 2 left + 14 new = 16 buffered, above the maximum of 10. Keep the newest 4.
    in = ramp(5, 14);
    buffer.write(in.data(), in.size());
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(15, 2));
    EXPECT_EQ(buffer.buffered(), 2u);
    auto stats = buffer.take_stats();
    EXPECT_EQ(stats.dropped, 12u);
    EXPECT_EQ(stats.underruns, 0u);
  }

  TEST(MicrophoneJitterBufferTest, DropsWhatDoesNotFitAndWrapsAround) {
    jitter_buffer_t buffer {8, 2, 8, 1000};
    auto in = ramp(1, 11);
    EXPECT_EQ(buffer.write(in.data(), in.size()), 8u);
    EXPECT_EQ(buffer.take_stats().dropped, 3u);

    std::vector<float> out(6);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(1, 6));
    // The ring wraps: 2 old samples at the end, then 5 new ones at the start.
    in = ramp(20, 5);
    EXPECT_EQ(buffer.write(in.data(), in.size()), 5u);
    out.resize(7);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, (std::vector<float> {7, 8, 20, 21, 22, 23, 24}));
  }

  TEST(MicrophoneJitterBufferTest, FlushesAndAveragesTheFillLevel) {
    jitter_buffer_t buffer {64, 4, 32, 1000};
    auto in = ramp(1, 10);
    buffer.write(in.data(), in.size());
    std::vector<float> out(2);
    buffer.read(out.data(), out.size());  // level 10
    buffer.read(out.data(), out.size());  // level 8
    auto stats = buffer.take_stats();
    EXPECT_DOUBLE_EQ(stats.avg_buffered_ms, 9.0);  // 9 samples at 1 kHz

    buffer.flush();
    EXPECT_EQ(buffer.buffered(), 0u);
    EXPECT_FALSE(buffer.playing());
    in = ramp(50, 4);
    buffer.write(in.data(), in.size());
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(50, 2));
    EXPECT_DOUBLE_EQ(buffer.take_stats().avg_buffered_ms, 4.0);
    EXPECT_DOUBLE_EQ(buffer.take_stats().avg_buffered_ms, 0.0);
  }

  TEST(MicrophoneJitterBufferTest, PrimesToAtLeastOneOutputBuffer) {
    // An output buffer larger than the prime level waits for a whole buffer instead of underrunning every time.
    jitter_buffer_t buffer {64, 2, 32, 1000};
    auto in = ramp(1, 5);
    buffer.write(in.data(), in.size());
    std::vector<float> out(8);
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, std::vector<float>(8, 0.0f));
    in = ramp(6, 3);
    buffer.write(in.data(), in.size());
    buffer.read(out.data(), out.size());
    EXPECT_EQ(out, ramp(1, 8));
    EXPECT_EQ(buffer.take_stats().underruns, 0u);
  }

  TEST(MicrophoneJitterBufferTest, SurvivesAConcurrentProducerAndConsumer) {
    jitter_buffer_t buffer {1024, 16, 512, 48000};
    std::atomic<bool> done {false};
    std::thread producer([&]() {
      float next = 1;
      for (int i = 0; i < 2000; ++i) {
        std::vector<float> chunk(32);
        for (auto &value : chunk) {
          value = next++;
        }
        buffer.write(chunk.data(), chunk.size());
        if (i % 16 == 0) {
          std::this_thread::yield();
        }
      }
      done = true;
    });
    // Whatever is dropped or padded, played samples always increase.
    float last = 0;
    std::vector<float> out(48);
    // Less than one read's worth left over stays in the buffer: it never primes again.
    while (!done || buffer.buffered() >= out.size()) {
      buffer.read(out.data(), out.size());
      for (auto value : out) {
        if (value != 0.0f) {
          ASSERT_GT(value, last);
          last = value;
        }
      }
    }
    producer.join();
    EXPECT_GT(last, 0.0f);
  }

  /**
   * @brief Platform output stand-in. The test thread plays the audio thread by reading the buffer it was given.
   */
  class fake_output_t: public microphone::output_t {
  public:
    std::string describe() const override {
      return "Fake Feed";
    }

    void watch(std::function<void()> changed) override {
      std::lock_guard lg {mutex};
      callback = std::move(changed);
      ++watches;
    }

    void unwatch() override {
      std::lock_guard lg {mutex};
      callback = nullptr;
      ++unwatches;
    }

    microphone::target_status_t status() override {
      return {present.load(), demand.load()};
    }

    bool start(jitter_buffer_t &target, std::string &error) override {
      if (fail_start) {
        error = "fake failure";
        return false;
      }
      buffer = &target;
      running = true;
      on_target = true;
      ++starts;
      return true;
    }

    void stop() override {
      running = false;
      ++stops;
    }

    bool running_on_target() override {
      return running && on_target;
    }

    /**
     * @brief Report a device change the way a CoreAudio listener would.
     */
    void change() {
      std::function<void()> cb;
      {
        std::lock_guard lg {mutex};
        cb = callback;
      }
      if (cb) {
        cb();
      }
    }

    /**
     * @brief Whether the service is watching for changes.
     *
     * @return True between watch() and unwatch().
     */
    bool watching() {
      std::lock_guard lg {mutex};
      return callback != nullptr;
    }

    std::atomic<bool> present {true};  ///< Target device exists.
    std::atomic<bool> demand {true};  ///< Something records the microphone.
    std::atomic<bool> fail_start {false};  ///< start() fails.
    std::atomic<bool> running {false};  ///< Between start() and stop().
    std::atomic<bool> on_target {true};  ///< False simulates a device that was re-created under the running output.
    std::atomic<int> starts {0};  ///< start() calls that succeeded.
    std::atomic<int> stops {0};  ///< stop() calls.
    std::atomic<int> watches {0};  ///< watch() calls.
    std::atomic<int> unwatches {0};  ///< unwatch() calls.
    std::atomic<jitter_buffer_t *> buffer {nullptr};  ///< Buffer given to start().

  private:
    std::mutex mutex;  ///< Guards callback.
    std::function<void()> callback;  ///< Change notification.
  };

  /**
   * @brief A TLS client for the microphone channel, with timeouts.
   */
  class mic_client_t {
  public:
    /**
     * @brief Connect and complete the TLS handshake with a client certificate.
     *
     * @param port Server port on 127.0.0.1.
     * @param creds Client certificate and key.
     */
    mic_client_t(unsigned short port, const crypto::creds_t &creds):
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
     * @brief Send raw bytes, reporting failure instead of throwing.
     *
     * @param data Bytes.
     * @return False when the connection is gone.
     */
    bool try_write(const std::string &data) {
      boost::system::error_code ec;
      boost::asio::write(stream, boost::asio::buffer(data), ec);
      return !ec;
    }

    /**
     * @brief Send a frame.
     *
     * @param type Frame type.
     * @param body Frame body.
     */
    void send(frame_e type, std::string_view body = {}) {
      write(microphone::make_frame(type, body));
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
      run(3s);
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
     * @brief Ask for a channel.
     *
     * @param path Resource path.
     * @param protocol Upgrade protocol.
     * @return Response head.
     */
    std::string upgrade(std::string_view path = microphone::RESOURCE_PATH, std::string_view protocol = microphone::UPGRADE_PROTOCOL) {
      return request("GET "s + std::string {path} + " HTTP/1.1\r\nHost: test\r\nConnection: Upgrade\r\nUpgrade: "s + std::string {protocol} + "\r\n\r\n");
    }

    /**
     * @brief Read one frame.
     *
     * @param timeout How long to wait.
     * @return Frame type and body, or nothing on timeout, error or EOF.
     */
    std::optional<std::pair<std::uint8_t, std::string>> read_frame(std::chrono::milliseconds timeout = 3s) {
      auto head = read_exactly(push_channel::FRAME_HEADER_SIZE, timeout);
      if (!head) {
        return std::nullopt;
      }
      auto header = push_channel::parse_frame_header(*head, microphone::MAX_BODY_BYTES);
      if (!header) {
        return std::nullopt;
      }
      auto body = read_exactly(header->body_size, timeout);
      if (!body) {
        return std::nullopt;
      }
      return std::make_pair(header->type, *body);
    }

    /**
     * @brief Read frames until one of a type arrives, answering nothing.
     *
     * @param type Wanted type.
     * @param timeout How long to wait for each frame.
     * @return Its body, or nothing when the connection ends or times out first.
     */
    std::optional<std::string> expect(frame_e type, std::chrono::milliseconds timeout = 3s) {
      while (auto frame = read_frame(timeout)) {
        if (frame->first == raw(type)) {
          return frame->second;
        }
      }
      return std::nullopt;
    }

    /**
     * @brief Read the response body that follows an error head.
     *
     * @return Remaining bytes until the server closes the connection.
     */
    std::string read_rest() {
      bool done = false;
      boost::asio::async_read(stream, buffer, boost::asio::transfer_all(), [&](const boost::system::error_code &, std::size_t) {
        done = true;
      });
      run(3s);
      auto data = buffer.data();
      return {boost::asio::buffers_begin(data), boost::asio::buffers_end(data)};
    }

  private:
    /**
     * @brief Read exactly some bytes.
     *
     * @param size Byte count.
     * @param timeout How long to wait.
     * @return The bytes, or nothing on timeout, error or EOF.
     */
    std::optional<std::string> read_exactly(std::size_t size, std::chrono::milliseconds timeout) {
      if (buffer.size() < size) {
        bool done = false;
        boost::system::error_code error;
        boost::asio::async_read(stream, buffer, boost::asio::transfer_at_least(size - buffer.size()), [&](const boost::system::error_code &ec, std::size_t) {
          error = ec;
          done = true;
        });
        run(timeout);
        if (!done || (error && buffer.size() < size)) {
          return std::nullopt;
        }
      }
      auto data = buffer.data();
      std::string out(boost::asio::buffers_begin(data), boost::asio::buffers_begin(data) + static_cast<std::ptrdiff_t>(size));
      buffer.consume(size);
      return out;
    }

    /**
     * @brief Build the client TLS settings.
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
     * @brief Run the client's I/O for a while; cancel what is still pending.
     *
     * @param timeout How long to run.
     */
    void run(std::chrono::milliseconds timeout) {
      io.restart();
      io.run_for(timeout);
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
   * @brief The microphone channel on a real HTTPS listener with production client verification.
   */
  struct MicrophoneChannelTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      original_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
      config::sunshine.flags[config::flag::FRESH_STATE] = true;
      nvhttp::test_support::reset_client_state();

      paired = crypto::gen_creds("Sunshine microphone test client", 2048);
      ASSERT_FALSE(nvhttp::test_support::add_client("laptop", paired.x509, true).empty());
      other = crypto::gen_creds("Sunshine microphone second client", 2048);
      ASSERT_FALSE(nvhttp::test_support::add_client("tablet", other.x509, true).empty());

      const auto server_creds = crypto::gen_creds("Sunshine microphone test host", 2048);
      certificate_file = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "microphone_cert.pem";
      private_key_file = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "microphone_key.pem";
      std::ofstream {certificate_file} << server_creds.x509;
      std::ofstream {private_key_file} << server_creds.pkey;
      start_server(timing(), true);
    }

    void TearDown() override {
      stop_server();
      nvhttp::test_support::reset_client_state();
      config::sunshine.flags[config::flag::FRESH_STATE] = original_fresh_state;
      std::error_code cleanup_error;
      std::filesystem::remove(certificate_file, cleanup_error);
      std::filesystem::remove(private_key_file, cleanup_error);
      BaseTest::TearDown();
    }

    /**
     * @brief Short intervals for tests. Pings are rare unless a test asks for them.
     *
     * @return Timing.
     */
    static microphone::timing_t timing() {
      microphone::timing_t t;
      t.tick = 20ms;
      t.ping_interval = 60s;
      t.check_interval = 50ms;
      t.silence_timeout = 2s;
      t.stop_delay = 200ms;
      return t;
    }

    /**
     * @brief Policy driven by the fixture's flags, with production authorization.
     *
     * @return Policy.
     */
    push_channel::policy_t policy() {
      return {
        [this]() {
          return enabled.load();
        },
        [](const std::string &cert) {
          return nvhttp::authorized_client_name(cert);
        },
        [this](const std::string &) {
          return streaming.load();
        },
      };
    }

    /**
     * @brief Start the services and the HTTPS listener.
     *
     * @param t Microphone timing.
     * @param with_output False to simulate a platform without microphone support.
     */
    void start_server(microphone::timing_t t, bool with_output) {
      std::unique_ptr<fake_output_t> fake;
      if (with_output) {
        fake = std::make_unique<fake_output_t>();
      }
      output = fake.get();
      start_server(t, std::move(fake));
    }

    /**
     * @brief Start the services and the HTTPS listener with a given output.
     *
     * @param t Microphone timing.
     * @param out Output for the service; output stays null unless it is the fixture's fake.
     */
    void start_server(microphone::timing_t t, std::unique_ptr<microphone::output_t> out) {
      service = std::make_shared<microphone::service_t>(std::move(out), policy(), t);
      service->start();
      // No platform clipboard: clipboard upgrades are still routed, and refused as unsupported.
      clipboard_service = std::make_shared<clipboard::service_t>(nullptr, policy());
      clipboard_service->start();

      server = nvhttp::test_support::make_clipboard_https_server(certificate_file.string(), private_key_file.string(), handler_scope, clipboard_service, service);
      server->io_service = std::make_shared<boost::asio::io_context>();
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      port = 0;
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

    /**
     * @brief Stop the services and the listener.
     */
    void stop_server() {
      if (service) {
        service->stop();
      }
      if (clipboard_service) {
        clipboard_service->stop();
      }
      if (server) {
        server->stop();
        server->io_service->stop();
      }
      if (io_thread.joinable()) {
        io_thread.join();
      }
      server.reset();
      service.reset();
      clipboard_service.reset();
      nvhttp::test_support::reset_clipboard_service();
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

    /**
     * @brief Connect, upgrade and say hello.
     *
     * @param client Connected client.
     */
    static void open(mic_client_t &client) {
      auto head = client.upgrade();
      ASSERT_TRUE(head.starts_with("HTTP/1.1 101 ")) << head;
      EXPECT_NE(head.find("Upgrade: sunshine-microphone/1"), std::string::npos) << head;
      client.send(frame_e::hello, R"({"rate":48000,"channels":1,"format":"s16le","frame_ms":10,"client":"test"})");
    }

    std::atomic<bool> enabled {true};  ///< Policy: passthrough on.
    std::atomic<bool> streaming {true};  ///< Policy: client streams.
    crypto::creds_t paired;  ///< Paired client credentials.
    crypto::creds_t other;  ///< Another paired client.
    fake_output_t *output = nullptr;  ///< Output owned by the service.
    std::shared_ptr<microphone::service_t> service;  ///< Service under test.
    std::shared_ptr<clipboard::service_t> clipboard_service;  ///< Clipboard service sharing the listener.
    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< HTTPS listener.
    std::shared_ptr<SimpleWeb::ScopeRunner> handler_scope;  ///< Server callback guard.
    std::thread io_thread;  ///< Runs the server.
    unsigned short port = 0;  ///< Listener port.
    bool original_fresh_state = false;  ///< Restored after the test.
    std::filesystem::path certificate_file;  ///< Server certificate.
    std::filesystem::path private_key_file;  ///< Server key.
  };

  TEST_F(MicrophoneChannelTest, StartsAfterHelloAndPlaysTheAudio) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));
    EXPECT_TRUE(service->playing());
    EXPECT_EQ(output->starts, 1);
    ASSERT_NE(output->buffer.load(), nullptr);

    // 30 ms primes the buffer; the test thread plays the audio thread.
    std::vector<std::int16_t> samples(1440);
    for (std::size_t i = 0; i < samples.size(); ++i) {
      samples[i] = static_cast<std::int16_t>(i);
    }
    client.send(frame_e::audio, pcm(samples));
    ASSERT_TRUE(eventually([this]() {
      return output->buffer.load()->buffered() == 1440;
    }));
    std::vector<float> out(480);
    output->buffer.load()->read(out.data(), out.size());
    EXPECT_FLOAT_EQ(out[0], 0.0f);
    EXPECT_FLOAT_EQ(out[479], 479.0f / 32768.0f);

    // Unknown frame types and odd sizes are skipped without closing the channel; pings are answered.
    client.send(static_cast<frame_e>(77), "x");
    client.send(frame_e::audio, "");
    client.send(frame_e::error, "client-side note");
    client.send(frame_e::ping, "abcdefgh");
    EXPECT_EQ(client.expect(frame_e::pong), "abcdefgh");
    EXPECT_EQ(service->session_count(), 1u);
  }

  TEST_F(MicrophoneChannelTest, StopsWhenNothingRecordsAndStartsAgain) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));

    // Demand gone briefly: no stop within the stop delay.
    output->demand = false;
    output->change();
    std::this_thread::sleep_for(50ms);
    output->demand = true;
    output->change();
    EXPECT_FALSE(client.read_frame(400ms));
    EXPECT_TRUE(service->playing());

    // Demand gone for longer than the delay: stop, and the output stops too.
    output->demand = false;
    output->change();
    ASSERT_TRUE(client.expect(frame_e::stop));
    EXPECT_FALSE(service->playing());
    EXPECT_FALSE(output->running);

    // Audio after stop is not played: the next start begins with an empty buffer.
    client.send(frame_e::audio, pcm({1, 2, 3}));
    client.send(frame_e::ping, "sync");
    ASSERT_EQ(client.expect(frame_e::pong), "sync");
    output->demand = true;
    output->change();
    ASSERT_TRUE(client.expect(frame_e::start));
    EXPECT_EQ(output->buffer.load()->buffered(), 0u);
    EXPECT_EQ(output->starts, 2);
  }

  TEST_F(MicrophoneChannelTest, WaitsForAMissingDeviceAndRetriesAFailedStart) {
    output->present = false;
    mic_client_t client {port, paired};
    open(client);
    EXPECT_FALSE(client.read_frame(300ms));
    EXPECT_EQ(service->session_count(), 1u);
    EXPECT_TRUE(output->watching());

    // The device appears but cannot be started: the client hears why and stays connected.
    output->fail_start = true;
    output->present = true;
    output->change();
    auto error = client.expect(frame_e::error);
    ASSERT_TRUE(error);
    EXPECT_NE(error->find("fake failure"), std::string::npos);
    EXPECT_FALSE(client.read_frame(200ms));

    // The next device change retries.
    output->fail_start = false;
    output->change();
    EXPECT_TRUE(client.expect(frame_e::start));
  }

  TEST_F(MicrophoneChannelTest, RestartsTheOutputWhenTheDeviceIsRecreated) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));

    // The audio service restarted under the running output: restart it without bothering the client.
    output->on_target = false;
    output->change();
    ASSERT_TRUE(eventually([this]() {
      return output->starts == 2 && output->running_on_target();
    }));
    EXPECT_TRUE(service->playing());
    client.send(frame_e::ping, "sync");
    auto frame = client.read_frame();
    ASSERT_TRUE(frame);
    EXPECT_EQ(frame->first, raw(frame_e::pong)) << "the client must not be told to stop or start";
    client.send(frame_e::audio, pcm(std::vector<std::int16_t>(480, 100)));
    EXPECT_TRUE(eventually([this]() {
      return output->buffer.load()->buffered() == 480;
    }));

    // A device change that leaves the output where it belongs restarts nothing.
    output->change();
    client.send(frame_e::ping, "again");
    EXPECT_EQ(client.expect(frame_e::pong), "again");
    EXPECT_EQ(output->starts, 2);

    // When the restart fails, the client is told to stop, and the next change starts it again.
    output->fail_start = true;
    output->on_target = false;
    output->change();
    ASSERT_TRUE(client.expect(frame_e::stop));
    EXPECT_FALSE(service->playing());
    output->fail_start = false;
    output->change();
    EXPECT_TRUE(client.expect(frame_e::start));
    EXPECT_TRUE(service->playing());
  }

  TEST_F(MicrophoneChannelTest, ClosesAClientThatDoesNotRead) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));
    // 64 KB pings whose pongs are never read: the host's send queue stops at 1 MB and the channel is closed.
    const auto ping = microphone::make_frame(frame_e::ping, std::string(microphone::MAX_BODY_BYTES, 'p'));
    for (int i = 0; i < 2000 && client.try_write(ping); ++i) {
      if (service->session_count() == 0) {
        break;
      }
    }
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0 && !service->playing();
    }));
  }

  TEST_F(MicrophoneChannelTest, RefusesAnUnsupportedHello) {
    mic_client_t client {port, paired};
    ASSERT_TRUE(client.upgrade().starts_with("HTTP/1.1 101 "));
    // Audio before hello is ignored.
    client.send(frame_e::audio, pcm({1}));
    client.send(frame_e::hello, R"({"rate":44100,"channels":2,"format":"s16le"})");
    auto error = client.expect(frame_e::error);
    ASSERT_TRUE(error);
    EXPECT_NE(error->find("48000"), std::string::npos) << *error;
    EXPECT_FALSE(client.read_frame());
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
    EXPECT_EQ(output->starts, 0);
  }

  TEST_F(MicrophoneChannelTest, ClosesTheChannelOnAnOversizedFrame) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));
    client.write(std::string("\0\x01\0\x02\x04", 5));
    EXPECT_FALSE(client.expect(frame_e::pong));
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0 && !service->playing() && !output->running;
    }));
  }

  TEST_F(MicrophoneChannelTest, AcceptsTheLargestFrame) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));
    client.send(frame_e::audio, std::string(microphone::MAX_BODY_BYTES, '\0'));
    client.send(frame_e::ping, "still here");
    EXPECT_EQ(client.expect(frame_e::pong), "still here");
  }

  TEST_F(MicrophoneChannelTest, ANewConnectionReplacesTheOldOne) {
    mic_client_t first {port, paired};
    open(first);
    ASSERT_TRUE(first.expect(frame_e::start));
    // Any paired client replaces the current one.
    mic_client_t second {port, other};
    open(second);
    EXPECT_FALSE(first.expect(frame_e::pong));
    ASSERT_TRUE(second.expect(frame_e::start));
    EXPECT_EQ(service->session_count(), 1u);
    second.send(frame_e::ping, "alive");
    EXPECT_EQ(second.expect(frame_e::pong), "alive");
  }

  TEST_F(MicrophoneChannelTest, ClosesWhenTheStreamEndsAndStopsWatching) {
    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));
    EXPECT_TRUE(output->watching());
    streaming = false;
    EXPECT_FALSE(client.expect(frame_e::pong));
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0 && !output->watching() && !output->running;
    }));
    EXPECT_EQ(output->stops, output->starts.load());
  }

  TEST_F(MicrophoneChannelTest, PingsAndDropsASilentClient) {
    stop_server();
    auto t = timing();
    t.ping_interval = 100ms;
    t.silence_timeout = 400ms;
    start_server(t, true);
    mic_client_t client {port, paired};
    open(client);
    auto ping = client.expect(frame_e::ping);
    ASSERT_TRUE(ping);
    EXPECT_EQ(ping->size(), 8u);
    // The client never answers, so it goes silent and is dropped.
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
  }

  TEST_F(MicrophoneChannelTest, RefusesClientsThatMayNotUseIt) {
    {
      mic_client_t client {port, paired};
      auto head = client.upgrade(microphone::RESOURCE_PATH, "websocket");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 400 ")) << head;
    }
    {
      mic_client_t client {port, paired};
      auto head = client.upgrade("/actions/microphone/extra");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 404 ")) << head;
    }
    {
      // The clipboard path still reaches the clipboard service (unsupported here).
      mic_client_t client {port, paired};
      auto head = client.upgrade(clipboard::RESOURCE_PATH, clipboard::UPGRADE_PROTOCOL);
      EXPECT_TRUE(head.starts_with("HTTP/1.1 403 ")) << head;
    }
    streaming = false;
    {
      mic_client_t client {port, paired};
      auto head = client.upgrade();
      EXPECT_TRUE(head.starts_with("HTTP/1.1 409 ")) << head;
      EXPECT_EQ(client.read_rest(), "client is not streaming");
    }
    enabled = false;
    {
      mic_client_t client {port, paired};
      EXPECT_TRUE(client.upgrade().starts_with("HTTP/1.1 403 "));
      EXPECT_EQ(client.read_rest(), "microphone passthrough is disabled on this host");
    }
    enabled = true;
    streaming = true;
    {
      // Not paired: the TLS layer's verification answers before the upgrade is considered.
      mic_client_t client {port, crypto::gen_creds("Sunshine microphone stranger", 2048)};
      auto head = client.upgrade();
      EXPECT_FALSE(head.starts_with("HTTP/1.1 101 ")) << head;
      EXPECT_NE(client.read_rest().find("status_code=\"401\""), std::string::npos);
    }
    EXPECT_EQ(service->session_count(), 0u);
  }

  TEST_F(MicrophoneChannelTest, RefusesOnPlatformsWithoutAnOutput) {
    stop_server();
    start_server(timing(), false);
    EXPECT_FALSE(service->supported());
    EXPECT_EQ(service->check_access(paired.x509), push_channel::access_e::disabled);
    mic_client_t client {port, paired};
    EXPECT_TRUE(client.upgrade().starts_with("HTTP/1.1 403 "));
    EXPECT_EQ(client.read_rest(), "microphone passthrough is not supported on this host");
  }

  TEST(MicrophoneServiceTest, DecidesAccessFromPolicy) {
    std::atomic<bool> enabled {true};
    std::atomic<bool> streaming {true};
    push_channel::policy_t policy {
      [&]() {
        return enabled.load();
      },
      [](const std::string &cert) -> std::optional<std::string> {
        if (cert == "paired") {
          return "phone"s;
        }
        return std::nullopt;
      },
      [&](const std::string &) {
        return streaming.load();
      },
    };
    microphone::service_t service {std::make_unique<fake_output_t>(), policy};
    std::string name;
    EXPECT_EQ(service.check_access("paired", &name), push_channel::access_e::allowed);
    EXPECT_EQ(name, "phone");
    EXPECT_EQ(service.check_access("stranger"), push_channel::access_e::unauthorized);
    streaming = false;
    EXPECT_EQ(service.check_access("paired"), push_channel::access_e::not_streaming);
    enabled = false;
    EXPECT_EQ(service.check_access("paired"), push_channel::access_e::disabled);
    EXPECT_TRUE(service.supported());
    EXPECT_EQ(service.session_count(), 0u);
    EXPECT_FALSE(service.playing());
    // stop() without start() and a second stop() are harmless.
    service.stop();
    service.stop();
  }

  // Plays a 1 kHz tone at -12 dBFS through the whole channel into a real device when SUNSHINE_TEST_MIC_DEVICE names
  // one, for example "BlackHole 16ch". Record the device's input meanwhile to check the tone.
  // SUNSHINE_TEST_MIC_SECONDS sets the duration (default 3). test_sunshine.log gets the playback statistics.
  TEST_F(MicrophoneChannelTest, PlaysAToneIntoARealDeviceWhenAsked) {
    const char *device = std::getenv("SUNSHINE_TEST_MIC_DEVICE");
    if (!device || !*device) {
      GTEST_SKIP() << "set SUNSHINE_TEST_MIC_DEVICE to an output device to run this test";
    }
    auto real = platf::make_microphone_output(device);
    if (!real) {
      GTEST_SKIP() << "no microphone output on this platform";
    }
    const char *seconds_text = std::getenv("SUNSHINE_TEST_MIC_SECONDS");
    const int seconds = seconds_text ? std::max(1, std::atoi(seconds_text)) : 3;
    stop_server();
    start_server(timing(), std::move(real));

    mic_client_t client {port, paired};
    open(client);
    ASSERT_TRUE(client.expect(frame_e::start));
    ASSERT_TRUE(service->playing());

    // 10 ms frames of a -12 dBFS sine, paced in real time like a microphone.
    constexpr double pi = 3.14159265358979323846;
    std::vector<std::int16_t> frame(480);
    std::size_t n = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < seconds * 100; ++i) {
      for (auto &sample : frame) {
        sample = static_cast<std::int16_t>(std::lround(8192.0 * std::sin(2.0 * pi * 1000.0 * static_cast<double>(n++) / 48000.0)));
      }
      client.send(frame_e::audio, pcm(frame));
      std::this_thread::sleep_until(t0 + (i + 1) * 10ms);
    }
    EXPECT_TRUE(service->playing());
    client.send(frame_e::ping, "done");
    EXPECT_EQ(client.expect(frame_e::pong), "done");
    // Stopping logs the statistics: frames, underruns, drops and the average buffer.
    stop_server();
    EXPECT_FALSE(service);
  }
}  // namespace
