/**
 * @file src/platform/windows/clipboard.h
 * @brief Declarations for the Win32 clipboard used for clipboard sharing.
 */
#pragma once

// standard includes
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

// local includes
#include "clipboard_formats.h"
#include "src/clipboard.h"

namespace platf::win_clipboard {
  /**
   * @brief Whether the clipboard may be used right now, or why not.
   */
  enum class access_e {
    allowed,  ///< A user is logged on to this session, and their desktop receives the input.
    inactive_session,  ///< Another session is shown, or none (fast user switching, a disconnected remote session).
    no_user,  ///< Nobody is logged on to this session.
    locked,  ///< The session is locked.
    other_desktop,  ///< The logon screen or a User Account Control prompt receives the input.
    unknown,  ///< Windows did not answer one of the questions.
  };

  /**
   * @brief Check whether the clipboard may be used.
   *
   * The installed host runs as SYSTEM inside the session of the console. The clipboard belongs to that session, and
   * Windows would let SYSTEM use it at any time. It is used only while its user is logged on and sees the desktop, and
   * not used when any of that cannot be confirmed.
   *
   * @return Access decision.
   */
  access_e current_access();

  /**
   * @brief Describe an access decision for logs.
   *
   * @param access Access decision.
   * @return Text such as "the session is locked".
   */
  std::string_view describe(access_e access);

  /**
   * @brief Create a clipboard with a custom access check.
   *
   * @param access Called before every read and write.
   * @return Clipboard, or nullptr when its window cannot be created.
   */
  std::unique_ptr<clipboard::board_t> make_clipboard_with(std::function<access_e()> access);

  /**
   * @brief Encode an image as PNG.
   *
   * @param image Image to encode.
   * @return PNG file, or nothing on failure.
   */
  std::optional<std::string> encode_png(const clipboard_formats::image_t &image);

  /**
   * @brief Decode a PNG file with the decoder that is part of Windows.
   *
   * @param png PNG file.
   * @return The image, or nothing when it is malformed or too large.
   */
  std::optional<clipboard_formats::image_t> decode_png(std::string_view png);
}  // namespace platf::win_clipboard
