/**
 * @file tests/unit/platform/windows/test_mic_output.cpp
 * @brief Test the WASAPI output of the microphone passthrough, as far as that works without a virtual audio device.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <string>

  // local includes
  #include "src/microphone.h"
  #include "src/platform/common.h"

namespace {
  TEST(WindowsMicOutputTest, NeedsADevice) {
    EXPECT_EQ(platf::make_microphone_output(""), nullptr);
  }

  TEST(WindowsMicOutputTest, ReportsAMissingDevice) {
    const auto output = platf::make_microphone_output("No such device (Sunshine test)");
    ASSERT_TRUE(output);
    EXPECT_EQ(output->describe(), "No such device (Sunshine test)");
    output->watch([]() {
      // Devices may change during the test.
    });
    EXPECT_FALSE(output->status().present);
    EXPECT_FALSE(output->running_on_target());

    microphone::jitter_buffer_t buffer {4800, 480, 2400};
    std::string error;
    EXPECT_FALSE(output->start(buffer, error));
    EXPECT_EQ(error, "device not found");
    EXPECT_FALSE(output->running_on_target());
    output->stop();
    output->unwatch();
    output->unwatch();
  }
}  // namespace
#endif
