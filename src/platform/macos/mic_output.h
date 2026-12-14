/**
 * @file src/platform/macos/mic_output.h
 * @brief Declarations for the CoreAudio output that plays a paired client's microphone.
 */
#pragma once

// standard includes
#include <string>

// platform includes
#include <CoreAudio/CoreAudio.h>

namespace platf::mic_output {
  /**
   * @brief Find an audio device by UID, or else by name.
   *
   * @param spec Device UID or name.
   * @param scope kAudioObjectPropertyScopeOutput or kAudioObjectPropertyScopeInput: the device must have channels there.
   * @return Device, or kAudioObjectUnknown.
   */
  AudioObjectID find_device(const std::string &spec, AudioObjectPropertyScope scope);

  /**
   * @brief Count a device's channels in one direction.
   *
   * @param device Device.
   * @param scope kAudioObjectPropertyScopeOutput or kAudioObjectPropertyScopeInput.
   * @return Channel count, 0 when unknown.
   */
  unsigned channel_count(AudioObjectID device, AudioObjectPropertyScope scope);

  /**
   * @brief Check whether host audio capture must not use an input device.
   *
   * The Sunshine Microphone carries the client's own microphone, and so does the input side of a loopback device that
   * mic_device points to. Capturing either would send the client's voice back to it.
   *
   * @param uid Device UID.
   * @param name Device name.
   * @return True when the device carries the microphone passthrough.
   */
  bool carries_microphone_passthrough(const std::string &uid, const std::string &name);
}  // namespace platf::mic_output
