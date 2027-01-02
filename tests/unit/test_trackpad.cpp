/**
 * @file tests/unit/test_trackpad.cpp
 * @brief Test trackpad gestures: wire format, gesture sequences, the watchdog, and the channel on the HTTPS port.
 */

// test includes
#include "../push_channel_client.h"
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// local includes
#include <src/clipboard.h>
#include <src/config.h>
#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/platform/common.h>
#include <src/trackpad.h>

namespace {
  using namespace std::chrono_literals;
  using namespace std::string_literals;
  using trackpad::frame_e;
  using trackpad::parse_e;
  using trackpad::phase_e;
  using trackpad::swipe_kind_e;
  using log_t = std::vector<std::string>;  ///< Calls an injector received.

  constexpr std::uint32_t ALL_CAPABILITIES = 0x1F;  ///< Every gesture of protocol version 1.

  /**
   * @brief Short name of a phase for call logs.
   *
   * @param phase Phase.
   * @return Name.
   */
  std::string phase_name(phase_e phase) {
    switch (phase) {
      case phase_e::none:
        return "none";
      case phase_e::began:
        return "began";
      case phase_e::changed:
        return "changed";
      case phase_e::ended:
        return "ended";
      case phase_e::cancelled:
        return "cancelled";
      case phase_e::may_begin:
        return "may_begin";
    }
    return "invalid";
  }

  /**
   * @brief Records gestures instead of playing them.
   */
  class fake_injector_t: public trackpad::injector_t {
  public:
    std::uint32_t capabilities() const override {
      return offered;
    }

    void scroll(const trackpad::scroll_t &event) override {
      if (event.momentum != phase_e::none) {
        add("momentum " + phase_name(event.momentum));
      } else {
        add("scroll " + phase_name(event.phase));
      }
    }

    void magnify(const trackpad::magnify_t &event) override {
      add("magnify " + phase_name(event.phase));
    }

    void rotate(const trackpad::rotate_t &event) override {
      add("rotate " + phase_name(event.phase));
    }

    void smart_zoom() override {
      add("smart_zoom");
    }

    void swipe(const trackpad::swipe_t &event) override {
      std::lock_guard lg {mutex};
      calls.push_back("swipe" + std::to_string(static_cast<int>(event.kind)) + " " + phase_name(event.phase));
      last_swipe = event;
    }

    /**
     * @brief Get the calls so far.
     *
     * @return Calls in order.
     */
    log_t log() const {
      std::lock_guard lg {mutex};
      return calls;
    }

    /**
     * @brief Get the last swipe step.
     *
     * @return Swipe step.
     */
    trackpad::swipe_t swipe_step() const {
      std::lock_guard lg {mutex};
      return last_swipe;
    }

    std::uint32_t offered = ALL_CAPABILITIES;  ///< Capabilities to report.

  private:
    /**
     * @brief Record a call.
     *
     * @param call Description.
     */
    void add(std::string call) {
      std::lock_guard lg {mutex};
      calls.push_back(std::move(call));
    }

    mutable std::mutex mutex;  ///< Guards everything below.
    log_t calls;  ///< Calls in order.
    trackpad::swipe_t last_swipe;  ///< Last swipe step.
  };

  TEST(TrackpadWireTest, BuildsTheHelloFrame) {
    EXPECT_EQ(trackpad::make_hello(0x1F), "\x00\x00\x00\x07\x01\x00\x01\x00\x00\x00\x1F"s);
    EXPECT_EQ(trackpad::make_hello(0x01020304), "\x00\x00\x00\x07\x01\x00\x01\x01\x02\x03\x04"s);
  }

  TEST(TrackpadWireTest, KeepsTheProtocolNumbering) {
    EXPECT_EQ(static_cast<int>(frame_e::hello), 1);
    EXPECT_EQ(static_cast<int>(frame_e::scroll), 2);
    EXPECT_EQ(static_cast<int>(frame_e::magnify), 3);
    EXPECT_EQ(static_cast<int>(frame_e::rotate), 4);
    EXPECT_EQ(static_cast<int>(frame_e::smart_zoom), 5);
    EXPECT_EQ(static_cast<int>(frame_e::swipe), 6);
    EXPECT_EQ(static_cast<int>(frame_e::ping), 7);
    EXPECT_EQ(static_cast<int>(frame_e::pong), 8);
    EXPECT_EQ(trackpad::CAP_SCROLL, 1u);
    EXPECT_EQ(trackpad::CAP_MAGNIFY, 2u);
    EXPECT_EQ(trackpad::CAP_ROTATE, 4u);
    EXPECT_EQ(trackpad::CAP_SMART_ZOOM, 8u);
    EXPECT_EQ(trackpad::CAP_SWIPE, 16u);
    EXPECT_EQ(trackpad::MAX_BODY_BYTES, 1024u);
  }

  TEST(TrackpadWireTest, ParsesEveryGesture) {
    trackpad::gesture_t gesture;

    // dx = 384/256, dy = -128/256; the extra byte is ignored.
    ASSERT_EQ(trackpad::parse_gesture(2, "\x02\x00\x00\x00\x01\x80\xFF\xFF\xFF\x80\x99"s, gesture), parse_e::ok);
    const auto scroll = std::get<trackpad::scroll_t>(gesture);
    EXPECT_EQ(scroll.phase, phase_e::changed);
    EXPECT_EQ(scroll.momentum, phase_e::none);
    EXPECT_DOUBLE_EQ(scroll.dx, 1.5);
    EXPECT_DOUBLE_EQ(scroll.dy, -0.5);

    ASSERT_EQ(trackpad::parse_gesture(3, "\x01\x00\x00\x40\x00"s, gesture), parse_e::ok);
    EXPECT_EQ(std::get<trackpad::magnify_t>(gesture).phase, phase_e::began);
    EXPECT_DOUBLE_EQ(std::get<trackpad::magnify_t>(gesture).delta, 0.25);

    ASSERT_EQ(trackpad::parse_gesture(4, "\x03\xFF\xFE\x00\x00"s, gesture), parse_e::ok);
    EXPECT_EQ(std::get<trackpad::rotate_t>(gesture).phase, phase_e::ended);
    EXPECT_DOUBLE_EQ(std::get<trackpad::rotate_t>(gesture).delta, -2.0);

    ASSERT_EQ(trackpad::parse_gesture(5, "", gesture), parse_e::ok);
    EXPECT_TRUE(std::holds_alternative<trackpad::smart_zoom_t>(gesture));

    ASSERT_EQ(trackpad::parse_gesture(6, "\x03\x04\xFF\xFF\x80\x00\x00\x03\x00\x00"s, gesture), parse_e::ok);
    const auto swipe = std::get<trackpad::swipe_t>(gesture);
    EXPECT_EQ(swipe.kind, swipe_kind_e::pinch);
    EXPECT_EQ(swipe.phase, phase_e::cancelled);
    EXPECT_DOUBLE_EQ(swipe.progress, -0.5);
    EXPECT_DOUBLE_EQ(swipe.velocity, 3.0);
  }

  TEST(TrackpadWireTest, ReportsTruncatedBodies) {
    trackpad::gesture_t gesture;
    const std::string zeros(16, '\0');
    for (const auto &[type, size] : std::vector<std::pair<std::uint8_t, std::size_t>> {{2, 10}, {3, 5}, {4, 5}, {6, 10}}) {
      for (std::size_t length = 0; length < size; ++length) {
        EXPECT_EQ(trackpad::parse_gesture(type, std::string_view {zeros}.substr(0, length), gesture), parse_e::malformed) << int {type} << ", " << length << " bytes";
      }
    }
  }

  TEST(TrackpadWireTest, SkipsWhatItDoesNotKnow) {
    trackpad::gesture_t gesture;
    // Types: hello and pong have no meaning here, 0 and 77 are unknown.
    for (const std::uint8_t type : {0, 1, 8, 77}) {
      EXPECT_EQ(trackpad::parse_gesture(type, "0123456789", gesture), parse_e::skipped) << int {type};
    }
    EXPECT_EQ(trackpad::parse_gesture(2, "\x06\x00"s + std::string(8, '\0'), gesture), parse_e::skipped);
    EXPECT_EQ(trackpad::parse_gesture(2, "\x00\xFF"s + std::string(8, '\0'), gesture), parse_e::skipped);
    EXPECT_EQ(trackpad::parse_gesture(3, "\x06"s + std::string(4, '\0'), gesture), parse_e::skipped);
    EXPECT_EQ(trackpad::parse_gesture(6, "\x00\x01"s + std::string(8, '\0'), gesture), parse_e::skipped);
    EXPECT_EQ(trackpad::parse_gesture(6, "\x04\x01"s + std::string(8, '\0'), gesture), parse_e::skipped);
    EXPECT_EQ(trackpad::parse_gesture(6, "\x01\x06"s + std::string(8, '\0'), gesture), parse_e::skipped);
    // A scroll step is either the fingers' or the momentum's.
    EXPECT_EQ(trackpad::parse_gesture(2, "\x02\x02"s + std::string(8, '\0'), gesture), parse_e::skipped);
  }

  /**
   * @brief A tracker with a fake injector and a clock that the test moves.
   */
  struct TrackpadTrackerTest: BaseTest {
    std::shared_ptr<fake_injector_t> injector = std::make_shared<fake_injector_t>();  ///< Records the calls.
    std::unique_ptr<trackpad::gesture_tracker_t> tracker = std::make_unique<trackpad::gesture_tracker_t>(injector, 500ms);  ///< Under test.
    trackpad::gesture_tracker_t::clock::time_point now {1000s};  ///< Current time.

    /**
     * @brief Send a finger scroll step.
     *
     * @param phase Phase.
     */
    void scroll(phase_e phase) {
      tracker->handle(trackpad::scroll_t {.phase = phase}, now);
    }

    /**
     * @brief Send a momentum step.
     *
     * @param phase Phase.
     */
    void momentum(phase_e phase) {
      tracker->handle(trackpad::scroll_t {.momentum = phase}, now);
    }

    /**
     * @brief Send a pinch step.
     *
     * @param phase Phase.
     */
    void magnify(phase_e phase) {
      tracker->handle(trackpad::magnify_t {.phase = phase}, now);
    }

    /**
     * @brief Send a rotation step.
     *
     * @param phase Phase.
     */
    void rotate(phase_e phase) {
      tracker->handle(trackpad::rotate_t {.phase = phase}, now);
    }

    /**
     * @brief Send a swipe step.
     *
     * @param phase Phase.
     * @param kind Swipe kind.
     * @param progress Progress.
     */
    void swipe(phase_e phase, swipe_kind_e kind = swipe_kind_e::horizontal, double progress = 0) {
      tracker->handle(trackpad::swipe_t {.kind = kind, .phase = phase, .progress = progress, .velocity = 2}, now);
    }
  };

  TEST_F(TrackpadTrackerTest, PassesWellFormedSequencesThrough) {
    scroll(phase_e::may_begin);
    scroll(phase_e::began);
    scroll(phase_e::changed);
    scroll(phase_e::ended);
    momentum(phase_e::began);
    momentum(phase_e::changed);
    momentum(phase_e::ended);
    scroll(phase_e::none);
    magnify(phase_e::began);
    rotate(phase_e::began);
    magnify(phase_e::changed);
    rotate(phase_e::cancelled);
    magnify(phase_e::ended);
    tracker->handle(trackpad::smart_zoom_t {}, now);
    swipe(phase_e::began);
    swipe(phase_e::changed);
    swipe(phase_e::ended);
    EXPECT_FALSE(tracker->deadline());
    EXPECT_FALSE(tracker->cancel_all());
    EXPECT_EQ(injector->log(), (log_t {
                                 "scroll may_begin",
                                 "scroll began",
                                 "scroll changed",
                                 "scroll ended",
                                 "momentum began",
                                 "momentum changed",
                                 "momentum ended",
                                 "scroll none",
                                 "magnify began",
                                 "rotate began",
                                 "magnify changed",
                                 "rotate cancelled",
                                 "magnify ended",
                                 "smart_zoom",
                                 "swipe1 began",
                                 "swipe1 changed",
                                 "swipe1 ended",
                               }));
  }

  TEST_F(TrackpadTrackerTest, DropsStepsOfGesturesThatAreNotOpen) {
    for (const auto phase : {phase_e::changed, phase_e::ended, phase_e::cancelled}) {
      scroll(phase);
      momentum(phase);
      magnify(phase);
      rotate(phase);
      swipe(phase);
    }
    // These phases exist only for scrolling, and momentum has no "may begin".
    for (const auto phase : {phase_e::none, phase_e::may_begin}) {
      magnify(phase);
      rotate(phase);
      swipe(phase);
    }
    momentum(phase_e::may_begin);
    EXPECT_TRUE(injector->log().empty());

    // Resting fingers have not scrolled yet.
    scroll(phase_e::may_begin);
    scroll(phase_e::changed);
    scroll(phase_e::cancelled);
    // A step of another kind than the open swipe.
    swipe(phase_e::began, swipe_kind_e::vertical);
    swipe(phase_e::changed, swipe_kind_e::pinch);
    swipe(phase_e::ended, swipe_kind_e::horizontal);
    swipe(phase_e::ended, swipe_kind_e::vertical);
    EXPECT_EQ(injector->log(), (log_t {"scroll may_begin", "scroll cancelled", "swipe2 began", "swipe2 ended"}));
  }

  TEST_F(TrackpadTrackerTest, CancelsAnOpenGestureWhenANewOneBegins) {
    magnify(phase_e::began);
    magnify(phase_e::began);
    rotate(phase_e::began);
    rotate(phase_e::began);
    swipe(phase_e::began);
    swipe(phase_e::began, swipe_kind_e::vertical);
    scroll(phase_e::began);
    scroll(phase_e::began);
    momentum(phase_e::began);
    scroll(phase_e::may_begin);
    EXPECT_EQ(injector->log(), (log_t {
                                 "magnify began",
                                 "magnify cancelled",
                                 "magnify began",
                                 "rotate began",
                                 "rotate cancelled",
                                 "rotate began",
                                 "swipe1 began",
                                 "swipe1 cancelled",
                                 "swipe2 began",
                                 "scroll began",
                                 "scroll cancelled",
                                 "scroll began",
                                 "scroll cancelled",
                                 "momentum began",
                                 "momentum ended",
                                 "scroll may_begin",
                               }));
  }

  TEST_F(TrackpadTrackerTest, CancelsAGestureThatGoesQuiet) {
    swipe(phase_e::began, swipe_kind_e::vertical, 0.1);
    now += 400ms;
    swipe(phase_e::changed, swipe_kind_e::vertical, 0.4);
    ASSERT_TRUE(tracker->deadline());
    EXPECT_EQ(*tracker->deadline(), now + 500ms);
    EXPECT_FALSE(tracker->expire(now + 499ms));
    EXPECT_TRUE(tracker->expire(now + 500ms));
    EXPECT_FALSE(tracker->deadline());
    EXPECT_EQ(injector->log(), (log_t {"swipe2 began", "swipe2 changed", "swipe2 cancelled"}));
    EXPECT_DOUBLE_EQ(injector->swipe_step().progress, 0.4);
    EXPECT_DOUBLE_EQ(injector->swipe_step().velocity, 0);

    // What the client still sends for it is dropped until the next began.
    swipe(phase_e::changed, swipe_kind_e::vertical);
    swipe(phase_e::ended, swipe_kind_e::vertical);
    EXPECT_EQ(injector->log().size(), 3u);
  }

  TEST_F(TrackpadTrackerTest, WatchesEachGestureOnItsOwn) {
    magnify(phase_e::began);
    now += 200ms;
    rotate(phase_e::began);
    EXPECT_EQ(*tracker->deadline(), now + 300ms);
    EXPECT_TRUE(tracker->expire(now + 300ms));
    EXPECT_EQ(*tracker->deadline(), now + 500ms);
    EXPECT_TRUE(tracker->expire(now + 500ms));
    EXPECT_EQ(injector->log(), (log_t {"magnify began", "rotate began", "magnify cancelled", "rotate cancelled"}));
  }

  TEST_F(TrackpadTrackerTest, LeavesAHeldScrollOpen) {
    scroll(phase_e::began);
    EXPECT_FALSE(tracker->deadline());
    EXPECT_FALSE(tracker->expire(now + 60s));
    scroll(phase_e::changed);
    EXPECT_EQ(injector->log(), (log_t {"scroll began", "scroll changed"}));
  }

  TEST_F(TrackpadTrackerTest, CancelsEverythingWhenItIsDestroyed) {
    scroll(phase_e::began);
    magnify(phase_e::began);
    rotate(phase_e::began);
    swipe(phase_e::began);
    tracker.reset();
    EXPECT_EQ(injector->log(), (log_t {
                                 "scroll began",
                                 "magnify began",
                                 "rotate began",
                                 "swipe1 began",
                                 "scroll cancelled",
                                 "magnify cancelled",
                                 "rotate cancelled",
                                 "swipe1 cancelled",
                               }));
  }

  TEST_F(TrackpadTrackerTest, EndsAnOpenMomentum) {
    momentum(phase_e::began);
    EXPECT_TRUE(tracker->cancel_all());
    EXPECT_FALSE(tracker->cancel_all());
    EXPECT_EQ(injector->log(), (log_t {"momentum began", "momentum ended"}));
  }

  TEST_F(TrackpadTrackerTest, DropsGesturesTheHostDoesNotOffer) {
    injector->offered = 0;
    scroll(phase_e::began);
    magnify(phase_e::began);
    rotate(phase_e::began);
    tracker->handle(trackpad::smart_zoom_t {}, now);
    swipe(phase_e::began);
    EXPECT_TRUE(injector->log().empty());
    EXPECT_FALSE(tracker->cancel_all());
  }

  /**
   * @brief A TLS client for the trackpad channel.
   */
  class trackpad_client_t: public push_channel_client_t {
  public:
    /**
     * @brief Connect and complete the TLS handshake with a client certificate.
     *
     * @param port Server port on 127.0.0.1.
     * @param creds Client certificate and key.
     */
    trackpad_client_t(unsigned short port, const crypto::creds_t &creds):
        push_channel_client_t {port, creds, trackpad::RESOURCE_PATH, trackpad::UPGRADE_PROTOCOL, trackpad::MAX_BODY_BYTES} {
    }
  };

  /**
   * @brief The trackpad channel on a real HTTPS listener with production client verification.
   */
  struct TrackpadChannelTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      original_fresh_state = config::sunshine.flags[config::flag::FRESH_STATE];
      config::sunshine.flags[config::flag::FRESH_STATE] = true;
      nvhttp::test_support::reset_client_state();

      paired = crypto::gen_creds("Sunshine trackpad test client", 2048);
      ASSERT_FALSE(nvhttp::test_support::add_client("laptop", paired.x509, true).empty());
      other = crypto::gen_creds("Sunshine trackpad second client", 2048);
      ASSERT_FALSE(nvhttp::test_support::add_client("desktop", other.x509, true).empty());

      const auto server_creds = crypto::gen_creds("Sunshine trackpad test host", 2048);
      certificate_file = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "trackpad_cert.pem";
      private_key_file = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / "trackpad_key.pem";
      std::ofstream {certificate_file} << server_creds.x509;
      std::ofstream {private_key_file} << server_creds.pkey;
      start_server(timing(), injector);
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
    static trackpad::timing_t timing() {
      trackpad::timing_t t;
      t.tick = 20ms;
      t.ping_interval = 60s;
      t.check_interval = 50ms;
      t.silence_timeout = 5s;
      t.gesture_timeout = 5s;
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
     * @brief Start the service and the HTTPS listener.
     *
     * @param t Timing.
     * @param target Injector, or nullptr to simulate a platform without one.
     */
    void start_server(trackpad::timing_t t, std::shared_ptr<trackpad::injector_t> target) {
      service = std::make_shared<trackpad::service_t>(std::move(target), policy(), t);
      // No platform clipboard: clipboard upgrades are still routed, and refused as unsupported.
      clipboard_service = std::make_shared<clipboard::service_t>(nullptr, policy());

      server = nvhttp::test_support::make_clipboard_https_server(certificate_file.string(), private_key_file.string(), handler_scope, clipboard_service, nullptr, service);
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
     * @brief Stop the listener and the service in the order nvhttp uses.
     */
    void stop_server() {
      if (server) {
        server->stop();
        server->io_service->stop();
      }
      if (io_thread.joinable()) {
        io_thread.join();
      }
      if (service) {
        service->stop();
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
     * @brief Wait until the injector received exactly these calls.
     *
     * @param expected Calls in order.
     */
    void expect_calls(const log_t &expected) {
      eventually([&]() {
        return injector->log().size() >= expected.size();
      });
      EXPECT_EQ(injector->log(), expected);
    }

    /**
     * @brief Connect, upgrade and read the hello.
     *
     * @param client Connected client.
     */
    static void open(trackpad_client_t &client) {
      auto head = client.upgrade();
      ASSERT_TRUE(head.starts_with("HTTP/1.1 101 ")) << head;
      EXPECT_NE(head.find("Upgrade: sunshine-trackpad/1"), std::string::npos) << head;
      auto hello = client.read_frame();
      ASSERT_TRUE(hello);
      EXPECT_EQ(hello->first, 1);
      EXPECT_EQ(hello->second, "\x00\x01\x00\x00\x00\x1F"s);
    }

    std::atomic<bool> enabled {true};  ///< Policy: gestures on.
    std::atomic<bool> streaming {true};  ///< Policy: client streams.
    crypto::creds_t paired;  ///< Paired client credentials.
    crypto::creds_t other;  ///< Another paired client.
    std::shared_ptr<fake_injector_t> injector = std::make_shared<fake_injector_t>();  ///< Records the gestures.
    std::shared_ptr<trackpad::service_t> service;  ///< Service under test.
    std::shared_ptr<clipboard::service_t> clipboard_service;  ///< Clipboard service sharing the listener.
    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;  ///< HTTPS listener.
    std::shared_ptr<SimpleWeb::ScopeRunner> handler_scope;  ///< Server callback guard.
    std::thread io_thread;  ///< Runs the server.
    unsigned short port = 0;  ///< Listener port.
    bool original_fresh_state = false;  ///< Restored after the test.
    std::filesystem::path certificate_file;  ///< Server certificate.
    std::filesystem::path private_key_file;  ///< Server key.
  };

  const std::string SWIPE_BEGAN = "\x01\x01\x00\x00\x10\x00\x00\x00\x00\x00"s;  ///< Body of a horizontal swipe's first frame.
  const std::string SCROLL_BEGAN = "\x01\x00\x00\x00\x01\x00\x00\x00\x01\x00"s;  ///< Body of a scroll's first frame.

  TEST_F(TrackpadChannelTest, PlaysGesturesAndAnswersPings) {
    trackpad_client_t client {port, paired};
    open(client);
    client.send(frame_e::scroll, SCROLL_BEGAN);
    client.send(frame_e::scroll, "\x03\x00"s + std::string(8, '\0'));
    client.send(frame_e::smart_zoom);
    // Unknown types, empty pongs and extra bytes do not disturb the channel.
    client.send(77, "x");
    client.send(frame_e::pong);
    client.send(frame_e::smart_zoom, "extra");
    client.send(frame_e::ping, "abc");
    EXPECT_EQ(client.expect(frame_e::pong), "abc");
    EXPECT_EQ(injector->log(), (log_t {"scroll began", "scroll ended", "smart_zoom", "smart_zoom"}));
    EXPECT_EQ(service->session_count(), 1u);
  }

  TEST_F(TrackpadChannelTest, CancelsAnOpenGestureOnDisconnect) {
    {
      trackpad_client_t client {port, paired};
      open(client);
      client.send(frame_e::swipe, SWIPE_BEGAN);
      client.send(frame_e::scroll, SCROLL_BEGAN);
      expect_calls({"swipe1 began", "scroll began"});
    }
    expect_calls({"swipe1 began", "scroll began", "scroll cancelled", "swipe1 cancelled"});
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
  }

  TEST_F(TrackpadChannelTest, CancelsAnOpenGestureWhenTheStreamEnds) {
    trackpad_client_t client {port, paired};
    open(client);
    client.send(frame_e::swipe, SWIPE_BEGAN);
    expect_calls({"swipe1 began"});
    streaming = false;
    EXPECT_FALSE(client.read_frame());
    expect_calls({"swipe1 began", "swipe1 cancelled"});
  }

  TEST_F(TrackpadChannelTest, CancelsAnOpenGestureWhenTheHostShutsDown) {
    trackpad_client_t client {port, paired};
    open(client);
    client.send(frame_e::swipe, SWIPE_BEGAN);
    expect_calls({"swipe1 began"});
    stop_server();
    EXPECT_EQ(injector->log(), (log_t {"swipe1 began", "swipe1 cancelled"}));
  }

  TEST_F(TrackpadChannelTest, CancelsAnOpenGestureWhenTheServiceStopsFirst) {
    trackpad_client_t client {port, paired};
    open(client);
    client.send(frame_e::swipe, SWIPE_BEGAN);
    expect_calls({"swipe1 began"});
    service->stop();
    expect_calls({"swipe1 began", "swipe1 cancelled"});
    trackpad_client_t late {port, paired};
    EXPECT_TRUE(late.upgrade().empty());
  }

  TEST_F(TrackpadChannelTest, TheWatchdogCancelsAQuietGesture) {
    stop_server();
    auto t = timing();
    t.gesture_timeout = 200ms;
    start_server(t, injector);
    trackpad_client_t client {port, paired};
    open(client);

    // Repeated frames keep the swipe alive for longer than the timeout.
    client.send(frame_e::swipe, SWIPE_BEGAN);
    for (int i = 0; i < 8; ++i) {
      std::this_thread::sleep_for(50ms);
      client.send(frame_e::swipe, "\x01\x02"s + std::string(8, '\0'));
    }
    client.send(frame_e::ping, "alive");
    ASSERT_EQ(client.expect(frame_e::pong), "alive");
    EXPECT_EQ(injector->log().size(), 9u);
    EXPECT_EQ(injector->log().back(), "swipe1 changed");

    // Silence cancels it, and the channel stays open.
    EXPECT_TRUE(eventually([this]() {
      return injector->log().back() == "swipe1 cancelled";
    }));
    client.send(frame_e::swipe, "\x01\x03"s + std::string(8, '\0'));
    client.send(frame_e::swipe, SWIPE_BEGAN);
    client.send(frame_e::swipe, "\x01\x03"s + std::string(8, '\0'));
    client.send(frame_e::ping, "sync");
    EXPECT_EQ(client.expect(frame_e::pong), "sync");
    const auto log = injector->log();
    ASSERT_EQ(log.size(), 12u);
    EXPECT_EQ(log[9], "swipe1 cancelled");
    EXPECT_EQ(log[10], "swipe1 began");
    EXPECT_EQ(log[11], "swipe1 ended");
  }

  TEST_F(TrackpadChannelTest, ClosesTheChannelOnMalformedFrames) {
    const std::vector<std::string> bad {
      "\x00\x00\x00\x00\x02"s,  // no room for the type
      "\x00\x00\x04\x02\x07"s,  // body of 1025 bytes
      "\xFF\xFF\xFF\xFF\x02"s,  // largest length
      "\x00\x00\x00\x03\x06\x01\x02"s,  // swipe cut off after the phase
    };
    log_t expected;
    for (const auto &bytes : bad) {
      trackpad_client_t client {port, paired};
      open(client);
      client.send(frame_e::swipe, SWIPE_BEGAN);
      client.write(bytes);
      EXPECT_FALSE(client.read_frame());
      expected.insert(expected.end(), {"swipe1 began", "swipe1 cancelled"});
      expect_calls(expected);
    }
  }

  TEST_F(TrackpadChannelTest, AcceptsTheLargestFrame) {
    trackpad_client_t client {port, paired};
    open(client);
    const std::string body(trackpad::MAX_BODY_BYTES, 'p');
    client.send(frame_e::ping, body);
    EXPECT_EQ(client.expect(frame_e::pong), body);
  }

  TEST_F(TrackpadChannelTest, ClosesAClientThatDoesNotRead) {
    trackpad_client_t client {port, paired};
    open(client);
    const auto ping = trackpad::make_frame(frame_e::ping, std::string(trackpad::MAX_BODY_BYTES, 'p'));
    for (int i = 0; i < 20000 && client.try_write(ping); ++i) {
      if (service->session_count() == 0) {
        break;
      }
    }
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
  }

  TEST_F(TrackpadChannelTest, KeepsOneChannelPerClient) {
    trackpad_client_t first {port, paired};
    open(first);
    first.send(frame_e::swipe, SWIPE_BEGAN);
    expect_calls({"swipe1 began"});
    trackpad_client_t second {port, other};
    open(second);
    EXPECT_EQ(service->session_count(), 2u);

    trackpad_client_t replacement {port, paired};
    open(replacement);
    EXPECT_FALSE(first.read_frame());
    EXPECT_EQ(service->session_count(), 2u);
    expect_calls({"swipe1 began", "swipe1 cancelled"});
    for (auto *client : {&second, &replacement}) {
      client->send(frame_e::ping, "here");
      EXPECT_EQ(client->expect(frame_e::pong), "here");
    }
  }

  TEST_F(TrackpadChannelTest, PingsAndDropsASilentClient) {
    stop_server();
    auto t = timing();
    t.ping_interval = 50ms;
    t.silence_timeout = 400ms;
    start_server(t, injector);
    trackpad_client_t client {port, paired};
    open(client);
    auto ping = client.expect(frame_e::ping);
    ASSERT_TRUE(ping);
    EXPECT_EQ(ping->size(), 8u);
    EXPECT_TRUE(eventually([this]() {
      return service->session_count() == 0;
    }));
  }

  TEST_F(TrackpadChannelTest, ClosesWhenTheClientMayNoLongerUseIt) {
    {
      trackpad_client_t client {port, paired};
      open(client);
      enabled = false;
      EXPECT_FALSE(client.read_frame());
      enabled = true;
    }
    {
      trackpad_client_t client {port, paired};
      open(client);
      nvhttp::test_support::reset_client_state();
      EXPECT_FALSE(client.read_frame());
    }
  }

  TEST_F(TrackpadChannelTest, RefusesClientsThatMayNotUseIt) {
    {
      trackpad_client_t client {port, paired};
      auto head = client.upgrade(trackpad::RESOURCE_PATH, "sunshine-trackpad/2");
      EXPECT_TRUE(head.starts_with("HTTP/1.1 400 ")) << head;
    }
    {
      trackpad_client_t client {port, paired};
      auto head = client.upgrade("/actions/trackpad/extra", trackpad::UPGRADE_PROTOCOL);
      EXPECT_TRUE(head.starts_with("HTTP/1.1 404 ")) << head;
    }
    streaming = false;
    {
      trackpad_client_t client {port, paired};
      EXPECT_TRUE(client.upgrade().starts_with("HTTP/1.1 409 "));
      EXPECT_EQ(client.read_rest(), "client is not streaming");
    }
    enabled = false;
    {
      trackpad_client_t client {port, paired};
      EXPECT_TRUE(client.upgrade().starts_with("HTTP/1.1 403 "));
      EXPECT_EQ(client.read_rest(), "trackpad gestures are disabled on this host");
    }
    enabled = true;
    streaming = true;
    {
      // Not paired: the TLS layer's verification answers before the upgrade is considered.
      trackpad_client_t client {port, crypto::gen_creds("Sunshine trackpad stranger", 2048)};
      auto head = client.upgrade();
      EXPECT_FALSE(head.starts_with("HTTP/1.1 101 ")) << head;
      EXPECT_NE(client.read_rest().find("status_code=\"401\""), std::string::npos);
    }
    EXPECT_EQ(service->session_count(), 0u);
  }

  TEST_F(TrackpadChannelTest, RefusesOnPlatformsWithoutAnInjector) {
    stop_server();
    start_server(timing(), nullptr);
    EXPECT_FALSE(service->supported());
    trackpad_client_t client {port, paired};
    EXPECT_TRUE(client.upgrade().starts_with("HTTP/1.1 403 "));
    EXPECT_EQ(client.read_rest(), "trackpad gestures are not supported on this host");
  }

  TEST(TrackpadPlatformTest, MacosAndWindowsHaveAnInjector) {
#if defined(__APPLE__) || defined(_WIN32)
    EXPECT_TRUE(platf::make_trackpad_injector());
#else
    EXPECT_FALSE(platf::make_trackpad_injector());
#endif
  }
}  // namespace
