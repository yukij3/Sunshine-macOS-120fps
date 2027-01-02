/**
 * @file src/platform/windows/audio.h
 * @brief Declarations for audio endpoint lookups shared by the Windows audio code.
 */
#pragma once

// platform includes
#include <mmdeviceapi.h>

// standard includes
#include <optional>
#include <string>

namespace platf::audio {
  /**
   * @brief Find an active output device the way `audio_sink` does.
   *
   * @param device_enum Device enumerator.
   * @param name Endpoint ID, or one of the names that the audio-info tool lists.
   * @return Endpoint ID, or nothing when no active output device matches.
   */
  std::optional<std::wstring> find_render_endpoint(IMMDeviceEnumerator *device_enum, const std::string &name);
}  // namespace platf::audio
