/**
 * @file tests/unit/platform/macos/test_mic_output.mm
 * @brief Unit tests for the CoreAudio output of microphone passthrough.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <chrono>
  #include <cstdlib>
  #include <thread>
  #include <vector>

  // local includes
  #include "src/config.h"
  #include "src/microphone.h"
  #include "src/platform/common.h"
  #include "src/platform/macos/mic_output.h"

namespace {
  using namespace std::chrono_literals;

  /**
   * @brief Restores the microphone passthrough options after a test.
   */
  struct MacMicOutputTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      passthrough = config::input.mic_passthrough;
      device = config::input.mic_device;
    }

    void TearDown() override {
      config::input.mic_passthrough = passthrough;
      config::input.mic_device = device;
      BaseTest::TearDown();
    }

    bool passthrough = true;  ///< Saved mic_passthrough.
    std::string device;  ///< Saved mic_device.
  };

  TEST_F(MacMicOutputTest, RecognizesDevicesThatCarryTheMicrophone) {
    config::input.mic_passthrough = true;
    config::input.mic_device.clear();
    EXPECT_TRUE(platf::mic_output::carries_microphone_passthrough("SunshineMicrophone_UID", "Sunshine Microphone"));
    EXPECT_FALSE(platf::mic_output::carries_microphone_passthrough("BlackHole16ch_UID", "BlackHole 16ch"));

    // The input side of a loopback device that mic_device points to carries it too, by name or UID.
    config::input.mic_device = "BlackHole 16ch";
    EXPECT_TRUE(platf::mic_output::carries_microphone_passthrough("BlackHole16ch_UID", "BlackHole 16ch"));
    config::input.mic_device = "BlackHole16ch_UID";
    EXPECT_TRUE(platf::mic_output::carries_microphone_passthrough("BlackHole16ch_UID", "BlackHole 16ch"));
    EXPECT_FALSE(platf::mic_output::carries_microphone_passthrough("BuiltInMicrophoneDevice", "MacBook Pro Microphone"));
    config::input.mic_passthrough = false;
    EXPECT_FALSE(platf::mic_output::carries_microphone_passthrough("BlackHole16ch_UID", "BlackHole 16ch"));
    // The Sunshine Microphone never is a capture source, whatever the options.
    EXPECT_TRUE(platf::mic_output::carries_microphone_passthrough("SunshineMicrophone_UID", "Sunshine Microphone"));
  }

  TEST_F(MacMicOutputTest, ReportsAMissingDevice) {
    EXPECT_EQ(platf::mic_output::find_device("", kAudioObjectPropertyScopeOutput), kAudioObjectUnknown);
    EXPECT_EQ(platf::mic_output::find_device("Sunshine test device that does not exist", kAudioObjectPropertyScopeOutput), kAudioObjectUnknown);

    auto output = platf::make_microphone_output("Sunshine test device that does not exist");
    ASSERT_TRUE(output);
    EXPECT_EQ(output->describe(), "Sunshine test device that does not exist");
    output->watch([]() {
    });
    auto status = output->status();
    EXPECT_FALSE(status.present);
    // Another device than the driver's feed is wanted whenever a client is connected.
    EXPECT_TRUE(status.demand);
    microphone::jitter_buffer_t buffer {4096, 1440, 7200};
    std::string error;
    EXPECT_FALSE(output->start(buffer, error));
    EXPECT_EQ(error, "device not found");
    EXPECT_FALSE(output->running_on_target());
    output->stop();
    output->unwatch();
    output->unwatch();
  }

  TEST_F(MacMicOutputTest, TargetsTheDriverFeedByDefault) {
    auto output = platf::make_microphone_output("");
    ASSERT_TRUE(output);
    EXPECT_EQ(output->describe(), microphone::FEED_DEVICE_NAME);
    output->watch([]() {
    });
    auto status = output->status();
    if (!status.present) {
      // Without the driver nothing can record the Sunshine Microphone.
      EXPECT_FALSE(status.demand);
    }
    output->unwatch();
  }

  /**
   * @brief Plays into a real device when SUNSHINE_TEST_MIC_DEVICE names one (for example "BlackHole 16ch").
   */
  TEST_F(MacMicOutputTest, PlaysIntoARealDeviceWhenAsked) {
    const char *name = std::getenv("SUNSHINE_TEST_MIC_DEVICE");
    if (!name || !*name) {
      GTEST_SKIP() << "set SUNSHINE_TEST_MIC_DEVICE to an output device to run this test";
    }
    auto output = platf::make_microphone_output(name);
    ASSERT_TRUE(output->status().present);
    microphone::jitter_buffer_t buffer {1 << 16, 1440, 7200};
    std::vector<float> quiet(48000, 0.0f);
    buffer.write(quiet.data(), 4800);
    std::string error;
    ASSERT_TRUE(output->start(buffer, error)) << error;
    EXPECT_TRUE(output->running_on_target());
    // The IOProc consumes the buffer in real time.
    std::this_thread::sleep_for(300ms);
    EXPECT_LT(buffer.buffered(), 4800u);
    output->stop();
    EXPECT_FALSE(output->running_on_target());
    const auto left = buffer.buffered();
    std::this_thread::sleep_for(100ms);
    EXPECT_EQ(buffer.buffered(), left);
  }
}  // namespace
#endif
