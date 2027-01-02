/**
 * @file src/platform/windows/clipboard_formats.cpp
 * @brief Definitions for converting between Windows clipboard formats and the formats of the clipboard channel.
 */
// standard includes
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstdio>

// local includes
#include "clipboard_formats.h"

using namespace std::literals;

namespace platf::clipboard_formats {
  namespace {
    constexpr std::size_t INFO_HEADER_SIZE = 40;  ///< sizeof(BITMAPINFOHEADER).
    constexpr std::size_t V3_HEADER_SIZE = 56;  ///< First header size that has an alpha mask.
    constexpr std::size_t MAX_HEADER_SIZE = 124;  ///< sizeof(BITMAPV5HEADER).
    constexpr std::uint32_t COMPRESSION_RGB = 0;  ///< BI_RGB.
    constexpr std::uint32_t COMPRESSION_BITFIELDS = 3;  ///< BI_BITFIELDS.
    constexpr std::uint32_t COMPRESSION_ALPHABITFIELDS = 6;  ///< BI_ALPHABITFIELDS.

    /**
     * @brief Read a little-endian unsigned integer.
     *
     * @param data Input.
     * @param offset Offset of the first byte; all bytes must be in range.
     * @param size Bytes to read, up to 4.
     * @return Value.
     */
    std::uint32_t get_le(std::string_view data, std::size_t offset, int size = 4) {
      std::uint32_t value = 0;
      for (int i = 0; i < size; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[offset + i])) << (8 * i);
      }
      return value;
    }

    /**
     * @brief Append a little-endian unsigned integer.
     *
     * @param out Destination.
     * @param value Value.
     * @param size Bytes to write.
     */
    void put_le(std::string &out, std::uint32_t value, int size = 4) {
      for (int i = 0; i < size; ++i) {
        out.push_back(static_cast<char>(value >> (8 * i) & 0xFF));
      }
    }

    /**
     * @brief Find text regardless of the case of ASCII letters.
     *
     * @param text Text to search.
     * @param lower Text to find, in lower case.
     * @param from Offset to start at.
     * @return Offset of the first match, or npos.
     */
    std::size_t find_nocase(std::string_view text, std::string_view lower, std::size_t from = 0) {
      if (from > text.size()) {
        return std::string_view::npos;
      }
      auto it = std::search(text.begin() + static_cast<std::ptrdiff_t>(from), text.end(), lower.begin(), lower.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == b;
      });
      return it == text.end() && !lower.empty() ? std::string_view::npos : static_cast<std::size_t>(it - text.begin());
    }

    /**
     * @brief Color channel described by a bit mask.
     */
    struct channel_t {
      std::uint32_t mask = 0;  ///< Bits of the channel in a pixel.

      /**
       * @brief Extract the channel and scale it to 8 bits.
       *
       * @param pixel Pixel value.
       * @return Channel value from 0 to 255.
       */
      std::uint8_t get(std::uint32_t pixel) const {
        if (!mask) {
          return 0;
        }
        const int shift = std::countr_zero(mask);
        const std::uint64_t max = mask >> shift;
        return static_cast<std::uint8_t>((static_cast<std::uint64_t>((pixel & mask) >> shift) * 255 + max / 2) / max);
      }
    };
  }  // namespace

  std::optional<std::string> html_from_cf_html(std::string_view data) {
    data = data.substr(0, data.find('\0'));
    // The header is plain ASCII and ends where the HTML starts; the offsets are in its first lines.
    const auto header = data.substr(0, 512);
    auto offset = [&header](std::string_view key) -> std::optional<std::size_t> {
      auto at = header.find(key);
      if (at == std::string_view::npos) {
        return std::nullopt;
      }
      at += key.size();
      std::size_t value = 0;
      auto [end, ec] = std::from_chars(header.data() + at, header.data() + header.size(), value);
      if (ec != std::errc {}) {
        return std::nullopt;
      }
      return value;
    };
    auto range = [&](std::string_view start_key, std::string_view end_key) -> std::optional<std::string_view> {
      const auto start = offset(start_key);
      const auto end = offset(end_key);
      if (!start || !end || *end <= *start || *end > data.size()) {
        return std::nullopt;
      }
      return data.substr(*start, *end - *start);
    };
    if (auto fragment = range("StartFragment:"sv, "EndFragment:"sv)) {
      std::string out {"<html><head><meta charset=\"utf-8\"></head><body>"};
      out += *fragment;
      out += "</body></html>";
      return out;
    }
    if (auto document = range("StartHTML:"sv, "EndHTML:"sv)) {
      return std::string {*document};
    }
    return std::nullopt;
  }

  std::string html_to_cf_html(std::string_view html) {
    auto fragment = html;
    if (auto body = find_nocase(html, "<body"sv); body != std::string_view::npos) {
      if (auto open = html.find('>', body); open != std::string_view::npos) {
        fragment = html.substr(open + 1);
        // The last closing tag ends the document; an earlier one can be part of a quoted text.
        std::size_t close = std::string_view::npos;
        for (auto at = find_nocase(fragment, "</body"sv); at != std::string_view::npos; at = find_nocase(fragment, "</body"sv, at + 1)) {
          close = at;
        }
        fragment = fragment.substr(0, close);
      }
    } else if (find_nocase(html.substr(0, 5), "<meta"sv) == 0) {
      // Chrome on macOS starts fragments with <meta charset='utf-8'>.
      if (auto end = html.find('>'); end != std::string_view::npos) {
        fragment = html.substr(end + 1);
      }
    }

    constexpr auto before = "<html><body>\r\n<!--StartFragment-->"sv;
    constexpr auto after = "<!--EndFragment-->\r\n</body>\r\n</html>"sv;
    auto header = [](std::size_t start_html, std::size_t end_html, std::size_t start_fragment, std::size_t end_fragment) {
      std::array<char, 160> buf {};
      std::snprintf(buf.data(), buf.size(), "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n", start_html, end_html, start_fragment, end_fragment);
      return std::string {buf.data()};
    };
    const auto start_html = header(0, 0, 0, 0).size();
    const auto start_fragment = start_html + before.size();
    const auto end_fragment = start_fragment + fragment.size();
    auto out = header(start_html, end_fragment + after.size(), start_fragment, end_fragment);
    out.reserve(end_fragment + after.size());
    out += before;
    out += fragment;
    out += after;
    return out;
  }

  std::string to_lf(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') {
        continue;
      }
      out.push_back(text[i]);
    }
    return out;
  }

  std::string to_crlf(std::string_view text) {
    std::string out;
    out.reserve(text.size() + static_cast<std::size_t>(std::ranges::count(text, '\n')));
    for (std::size_t i = 0; i < text.size(); ++i) {
      if (text[i] == '\n' && (i == 0 || text[i - 1] != '\r')) {
        out.push_back('\r');
      }
      out.push_back(text[i]);
    }
    return out;
  }

  std::optional<image_t> image_from_dib(std::string_view data) {
    if (data.size() < INFO_HEADER_SIZE) {
      return std::nullopt;
    }
    const std::size_t header_size = get_le(data, 0);
    if (header_size < INFO_HEADER_SIZE || header_size > MAX_HEADER_SIZE || header_size > data.size()) {
      return std::nullopt;
    }
    const auto width = static_cast<std::int32_t>(get_le(data, 4));
    const auto signed_height = static_cast<std::int32_t>(get_le(data, 8));
    const auto bits = get_le(data, 14, 2);
    const auto compression = get_le(data, 16);
    const auto colors_used = get_le(data, 32);
    const bool bottom_up = signed_height > 0;
    const auto height = bottom_up ? static_cast<std::int64_t>(signed_height) : -static_cast<std::int64_t>(signed_height);
    if (width <= 0 || height <= 0 || static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) > MAX_PIXELS) {
      return std::nullopt;
    }
    if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) {
      return std::nullopt;
    }

    // Masks follow a BITMAPINFOHEADER and are part of the larger headers.
    const bool bitfields = compression == COMPRESSION_BITFIELDS || compression == COMPRESSION_ALPHABITFIELDS;
    if (!bitfields && compression != COMPRESSION_RGB) {
      return std::nullopt;
    }
    std::size_t offset = header_size;
    channel_t red;
    channel_t green;
    channel_t blue;
    channel_t alpha;
    if (bitfields) {
      if (bits != 16 && bits != 32) {
        return std::nullopt;
      }
      const std::size_t mask_count = compression == COMPRESSION_ALPHABITFIELDS ? 4 : 3;
      if (header_size == INFO_HEADER_SIZE) {
        offset += mask_count * 4;
      }
      if (data.size() < INFO_HEADER_SIZE + mask_count * 4) {
        return std::nullopt;
      }
      red.mask = get_le(data, INFO_HEADER_SIZE);
      green.mask = get_le(data, INFO_HEADER_SIZE + 4);
      blue.mask = get_le(data, INFO_HEADER_SIZE + 8);
      if (mask_count == 4 || header_size >= V3_HEADER_SIZE) {
        alpha.mask = get_le(data, INFO_HEADER_SIZE + 12);
      }
    } else if (bits == 16) {
      red.mask = 0x7C00;
      green.mask = 0x03E0;
      blue.mask = 0x001F;
    } else if (bits == 32) {
      red.mask = 0x00FF0000;
      green.mask = 0x0000FF00;
      blue.mask = 0x000000FF;
      if (header_size >= V3_HEADER_SIZE) {
        alpha.mask = get_le(data, INFO_HEADER_SIZE + 12);
      }
    }

    // The color table is required up to 8 bits per pixel; with more it is only a hint for the display.
    const std::size_t table_size = colors_used != 0 ? colors_used : (bits <= 8 ? std::size_t {1} << bits : 0);
    if (table_size > 256 || (bits <= 8 && table_size > (std::size_t {1} << bits))) {
      return std::nullopt;
    }
    const auto table = offset;
    offset += table_size * 4;
    const std::size_t stride = (static_cast<std::size_t>(width) * bits + 31) / 32 * 4;
    if (offset > data.size() || (data.size() - offset) / stride < static_cast<std::size_t>(height)) {
      return std::nullopt;
    }

    image_t image;
    image.width = static_cast<std::uint32_t>(width);
    image.height = static_cast<std::uint32_t>(height);
    image.pixels.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4);
    bool any_alpha = false;
    auto *out = image.pixels.data();
    for (std::size_t y = 0; y < image.height; ++y) {
      const auto row = data.substr(offset + (bottom_up ? image.height - 1 - y : y) * stride, stride);
      for (std::size_t x = 0; x < image.width; ++x, out += 4) {
        out[3] = 255;
        if (bits <= 8) {
          const auto byte = static_cast<std::uint8_t>(row[x * bits / 8]);
          const auto index = byte >> (8 - bits - x * bits % 8) & ((1u << bits) - 1);
          if (index < table_size) {
            for (std::size_t c = 0; c < 3; ++c) {
              out[c] = static_cast<std::uint8_t>(data[table + index * 4 + c]);
            }
          }
        } else if (bits == 24) {
          for (std::size_t c = 0; c < 3; ++c) {
            out[c] = static_cast<std::uint8_t>(row[x * 3 + c]);
          }
        } else {
          const auto pixel = get_le(row, x * bits / 8, static_cast<int>(bits / 8));
          out[0] = blue.get(pixel);
          out[1] = green.get(pixel);
          out[2] = red.get(pixel);
          if (alpha.mask) {
            out[3] = alpha.get(pixel);
            any_alpha = any_alpha || out[3] != 0;
          }
        }
      }
    }
    if (alpha.mask && !any_alpha) {
      // Many apps leave the alpha channel zero, meaning that they do not use it.
      for (std::size_t i = 3; i < image.pixels.size(); i += 4) {
        image.pixels[i] = 255;
      }
    }
    image.has_alpha = any_alpha;
    return image;
  }

  std::string image_to_dib(const image_t &image) {
    const std::size_t stride = (static_cast<std::size_t>(image.width) * 24 + 31) / 32 * 4;
    const std::size_t size = stride * image.height;
    std::string out;
    out.reserve(INFO_HEADER_SIZE + size);
    put_le(out, INFO_HEADER_SIZE);
    put_le(out, image.width);
    put_le(out, image.height);
    put_le(out, 1, 2);  // planes
    put_le(out, 24, 2);  // bits per pixel
    put_le(out, COMPRESSION_RGB);
    put_le(out, static_cast<std::uint32_t>(size));
    put_le(out, 0);  // horizontal resolution
    put_le(out, 0);  // vertical resolution
    put_le(out, 0);  // colors used
    put_le(out, 0);  // important colors
    for (std::size_t y = image.height; y-- > 0;) {
      const auto *in = image.pixels.data() + y * image.width * 4;
      for (std::size_t x = 0; x < image.width; ++x, in += 4) {
        for (std::size_t c = 0; c < 3; ++c) {
          out.push_back(static_cast<char>((in[c] * in[3] + 255 * (255 - in[3]) + 127) / 255));
        }
      }
      out.append(stride - static_cast<std::size_t>(image.width) * 3, '\0');
    }
    return out;
  }
}  // namespace platf::clipboard_formats
