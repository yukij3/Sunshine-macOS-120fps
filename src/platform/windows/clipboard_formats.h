/**
 * @file src/platform/windows/clipboard_formats.h
 * @brief Declarations for converting between Windows clipboard formats and the formats of the clipboard channel.
 *
 * Nothing here calls Windows. The input comes from other apps and is not trusted: every offset and size is checked.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace platf::clipboard_formats {
  constexpr std::size_t MAX_PIXELS = 64u << 20;  ///< Largest image that is converted, in pixels (8K is half of it).

  /**
   * @brief An image in top-down rows of blue, green, red and alpha bytes, without padding.
   */
  struct image_t {
    std::uint32_t width = 0;  ///< Width in pixels.
    std::uint32_t height = 0;  ///< Height in pixels.
    bool has_alpha = false;  ///< The alpha bytes carry transparency; otherwise they are all 255.
    std::vector<std::uint8_t> pixels;  ///< width * height * 4 bytes, alpha not premultiplied.
  };

  /**
   * @brief Extract the HTML from the "HTML Format" clipboard format.
   *
   * @param data Header with byte offsets, followed by UTF-8 HTML.
   * @return UTF-8 document holding the copied fragment, or nothing when the offsets are missing or wrong.
   */
  std::optional<std::string> html_from_cf_html(std::string_view data);

  /**
   * @brief Build the "HTML Format" clipboard format.
   *
   * @param html UTF-8 document or fragment.
   * @return Header with byte offsets, followed by a document that marks the fragment.
   */
  std::string html_to_cf_html(std::string_view html);

  /**
   * @brief Convert Windows line endings to LF.
   *
   * @param text Text.
   * @return Text with every CR LF replaced; a lone CR is kept.
   */
  std::string to_lf(std::string_view text);

  /**
   * @brief Convert line endings to CR LF, as Windows apps expect.
   *
   * @param text Text with LF or CR LF line endings.
   * @return Text with CR LF line endings.
   */
  std::string to_crlf(std::string_view text);

  /**
   * @brief Decode the CF_DIB or CF_DIBV5 clipboard format.
   *
   * @param data Bitmap header, color table and pixels.
   * @return The image, or nothing when it is malformed, too large or compressed.
   */
  std::optional<image_t> image_from_dib(std::string_view data);

  /**
   * @brief Build the CF_DIB clipboard format: 24 bits per pixel, transparent pixels blended with white.
   *
   * @param image Image to convert.
   * @return Bitmap header and pixels.
   */
  std::string image_to_dib(const image_t &image);
}  // namespace platf::clipboard_formats
