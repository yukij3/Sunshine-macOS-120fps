/**
 * @file tests/unit/platform/windows/test_clipboard_formats.cpp
 * @brief Test the conversions between Windows clipboard formats and the formats of the clipboard channel.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <cstdint>
  #include <initializer_list>
  #include <string>
  #include <vector>

  // local includes
  #include "src/platform/windows/clipboard_formats.h"

namespace {
  using namespace platf::clipboard_formats;

  /**
   * @brief Append little-endian integers.
   *
   * @param out Destination.
   * @param values Values.
   * @param size Bytes per value.
   */
  void put(std::string &out, std::initializer_list<std::uint32_t> values, int size = 4) {
    for (auto value : values) {
      for (int i = 0; i < size; ++i) {
        out.push_back(static_cast<char>(value >> (8 * i)));
      }
    }
  }

  /**
   * @brief Build a bitmap header.
   *
   * @param size Header size; fields after the first 40 bytes are zero.
   * @param width Width.
   * @param height Height; negative for top-down rows.
   * @param bits Bits per pixel.
   * @param compression Compression.
   * @param colors Colors in the table.
   * @return Header bytes.
   */
  std::string header(std::uint32_t size, std::int32_t width, std::int32_t height, std::uint32_t bits, std::uint32_t compression = 0, std::uint32_t colors = 0) {
    std::string out;
    put(out, {size, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)});
    put(out, {1, bits}, 2);
    put(out, {compression, 0, 0, 0, colors, 0});
    out.resize(size, '\0');
    return out;
  }

  /**
   * @brief Get one decoded pixel.
   *
   * @param image Image.
   * @param x Column.
   * @param y Row from the top.
   * @return 0xAARRGGBB.
   */
  std::uint32_t pixel(const image_t &image, std::size_t x, std::size_t y) {
    const auto *p = image.pixels.data() + (y * image.width + x) * 4;
    return static_cast<std::uint32_t>(p[3]) << 24 | static_cast<std::uint32_t>(p[2]) << 16 | static_cast<std::uint32_t>(p[1]) << 8 | p[0];
  }

  TEST(WindowsClipboardFormatsTest, ExtractsTheFragmentOfCfHtml) {
    const std::string body = "<html><body>\r\n<!--StartFragment--><b>\xC3\xA9</b><!--EndFragment-->\r\n</body></html>";
    const std::string head = "Version:0.9\r\nStartHTML:0000000105\r\nEndHTML:0000000182\r\nStartFragment:0000000139\r\nEndFragment:0000000148\r\n";
    ASSERT_EQ(head.size(), 105u);
    const auto html = html_from_cf_html(head + body + std::string("\0junk", 5));
    ASSERT_TRUE(html);
    EXPECT_EQ(*html, "<html><head><meta charset=\"utf-8\"></head><body><b>\xC3\xA9</b></body></html>");
  }

  TEST(WindowsClipboardFormatsTest, UsesTheDocumentWithoutAFragment) {
    EXPECT_EQ(html_from_cf_html("Version:1.0\r\nStartHTML:47\r\nEndHTML:58\r\nabcdefgh<p>text</p>"), "<p>text</p>");
  }

  TEST(WindowsClipboardFormatsTest, RejectsWrongCfHtmlOffsets) {
    EXPECT_FALSE(html_from_cf_html(""));
    EXPECT_FALSE(html_from_cf_html("<b>no header</b>"));
    EXPECT_FALSE(html_from_cf_html("StartFragment:5\r\nEndFragment:9999\r\n"));
    EXPECT_FALSE(html_from_cf_html("StartFragment:20\r\nEndFragment:10\r\n"));
    EXPECT_FALSE(html_from_cf_html("StartFragment:-1\r\nEndFragment:-1\r\n"));
    EXPECT_FALSE(html_from_cf_html("StartFragment:99999999999999999999999\r\nEndFragment:10\r\n"));
  }

  TEST(WindowsClipboardFormatsTest, BuildsCfHtmlThatReadsBack) {
    const auto check = [](const std::string &html, const std::string &fragment) {
      const auto cf_html = html_to_cf_html(html);
      EXPECT_TRUE(cf_html.starts_with("Version:0.9\r\nStartHTML:"));
      EXPECT_NE(cf_html.find("<!--StartFragment-->" + fragment + "<!--EndFragment-->"), std::string::npos) << cf_html;
      EXPECT_EQ(html_from_cf_html(cf_html), "<html><head><meta charset=\"utf-8\"></head><body>" + fragment + "</body></html>");
    };
    check("<b>x</b>", "<b>x</b>");
    check("<meta charset='utf-8'><i>\xE2\x82\xAC</i>", "<i>\xE2\x82\xAC</i>");
    check("<HTML><HEAD><title>t</title></HEAD><BODY class=\"a\"><p>y</p></BODY></HTML>", "<p>y</p>");
    check("<body><code>&lt;/body</code></body> tail", "<code>&lt;/body</code>");
    check("<body>never closed", "never closed");
  }

  TEST(WindowsClipboardFormatsTest, ConvertsLineEndings) {
    EXPECT_EQ(to_lf("a\r\nb\nc\rd\r\n"), "a\nb\nc\rd\n");
    EXPECT_EQ(to_crlf("a\nb\r\nc\n"), "a\r\nb\r\nc\r\n");
    EXPECT_EQ(to_crlf("\n"), "\r\n");
    EXPECT_EQ(to_lf(""), "");
    EXPECT_EQ(to_crlf(""), "");
  }

  TEST(WindowsClipboardFormatsTest, Decodes24BitBitmapsBottomUp) {
    // Two rows of one pixel, each padded to four bytes. The first row in memory is the bottom one.
    auto dib = header(40, 1, 2, 24) + std::string("\x01\x02\x03\0\x0A\x0B\x0C\0", 8);
    const auto image = image_from_dib(dib);
    ASSERT_TRUE(image);
    EXPECT_EQ(image->width, 1u);
    EXPECT_EQ(image->height, 2u);
    EXPECT_FALSE(image->has_alpha);
    EXPECT_EQ(pixel(*image, 0, 0), 0xFF0C0B0Au);
    EXPECT_EQ(pixel(*image, 0, 1), 0xFF030201u);

    dib.pop_back();
    EXPECT_FALSE(image_from_dib(dib));
  }

  TEST(WindowsClipboardFormatsTest, Decodes32BitBitmaps) {
    // Without an alpha mask, the fourth byte means nothing.
    auto plain = header(40, 2, -1, 32);
    put(plain, {0x00112233, 0x80445566});
    auto image = image_from_dib(plain);
    ASSERT_TRUE(image);
    EXPECT_FALSE(image->has_alpha);
    EXPECT_EQ(pixel(*image, 0, 0), 0xFF112233u);
    EXPECT_EQ(pixel(*image, 1, 0), 0xFF445566u);

    // Masks after a BITMAPINFOHEADER, here with red and blue swapped.
    auto masks = header(40, 1, -1, 32, 3);
    put(masks, {0x000000FF, 0x0000FF00, 0x00FF0000, 0x00112233});
    image = image_from_dib(masks);
    ASSERT_TRUE(image);
    EXPECT_EQ(pixel(*image, 0, 0), 0xFF332211u);

    // A BITMAPV5HEADER with transparency.
    std::string masks_v5;
    put(masks_v5, {0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000});
    auto v5 = header(124, 2, -1, 32, 3);
    v5.replace(40, masks_v5.size(), masks_v5);
    auto transparent = v5;
    put(transparent, {0x00112233, 0x80445566});
    image = image_from_dib(transparent);
    ASSERT_TRUE(image);
    EXPECT_TRUE(image->has_alpha);
    EXPECT_EQ(pixel(*image, 0, 0), 0x00112233u);
    EXPECT_EQ(pixel(*image, 1, 0), 0x80445566u);

    // An alpha channel that is zero everywhere is not used.
    put(v5, {0x00112233, 0x00445566});
    image = image_from_dib(v5);
    ASSERT_TRUE(image);
    EXPECT_FALSE(image->has_alpha);
    EXPECT_EQ(pixel(*image, 1, 0), 0xFF445566u);
  }

  TEST(WindowsClipboardFormatsTest, DecodesSmallColorDepths) {
    // 5 bits per channel: pure red, green and blue, and a padding pixel.
    auto rgb555 = header(40, 3, -1, 16);
    put(rgb555, {0x7C00, 0x03E0, 0x001F, 0}, 2);
    auto image = image_from_dib(rgb555);
    ASSERT_TRUE(image);
    EXPECT_EQ(pixel(*image, 0, 0), 0xFFFF0000u);
    EXPECT_EQ(pixel(*image, 1, 0), 0xFF00FF00u);
    EXPECT_EQ(pixel(*image, 2, 0), 0xFF0000FFu);

    // Ten monochrome pixels with a table of two colors: 1000000001.
    auto mono = header(40, 10, -1, 1, 0, 2);
    put(mono, {0x00000000, 0x00FFAA55});
    mono += std::string("\x80\x40\0\0", 4);
    image = image_from_dib(mono);
    ASSERT_TRUE(image);
    EXPECT_EQ(pixel(*image, 0, 0), 0xFFFFAA55u);
    EXPECT_EQ(pixel(*image, 1, 0), 0xFF000000u);
    EXPECT_EQ(pixel(*image, 9, 0), 0xFFFFAA55u);

    // A pixel that names a color outside the table is black.
    auto indexed = header(40, 2, -1, 8, 0, 1);
    put(indexed, {0x00010203});
    indexed += std::string("\0\x07\0\0", 4);
    image = image_from_dib(indexed);
    ASSERT_TRUE(image);
    EXPECT_EQ(pixel(*image, 0, 0), 0xFF010203u);
    EXPECT_EQ(pixel(*image, 1, 0), 0xFF000000u);
  }

  TEST(WindowsClipboardFormatsTest, RejectsMalformedBitmaps) {
    const std::string data(4096, '\0');
    EXPECT_FALSE(image_from_dib(""));
    EXPECT_FALSE(image_from_dib(data));
    EXPECT_FALSE(image_from_dib(header(40, 0, 1, 32) + data));
    EXPECT_FALSE(image_from_dib(header(40, -1, 1, 32) + data));
    EXPECT_FALSE(image_from_dib(header(40, 1, 0, 32) + data));
    EXPECT_FALSE(image_from_dib(header(40, 1, INT32_MIN, 32) + data));
    EXPECT_FALSE(image_from_dib(header(40, 0x7FFFFFFF, 0x7FFFFFFF, 32) + data));
    EXPECT_FALSE(image_from_dib(header(40, 1, 1, 7) + data));
    EXPECT_FALSE(image_from_dib(header(40, 1, 1, 24, 3) + data));
    EXPECT_FALSE(image_from_dib(header(40, 1, 1, 8, 1) + data));  // run-length encoding
    EXPECT_FALSE(image_from_dib(header(40, 1, 1, 0, 5) + data));  // PNG in a bitmap
    EXPECT_FALSE(image_from_dib(header(40, 1, 1, 8, 0, 0xFFFFFFFF) + data));
    EXPECT_FALSE(image_from_dib(header(40, 1, 1, 32, 3)));
    EXPECT_FALSE(image_from_dib(header(124, 64, 64, 32)));
  }

  TEST(WindowsClipboardFormatsTest, BuildsBitmapsOnWhite) {
    image_t image;
    image.width = 1;
    image.height = 2;
    image.has_alpha = true;
    image.pixels = {10, 20, 30, 255, 10, 20, 30, 0};
    const auto dib = image_to_dib(image);
    ASSERT_EQ(dib.size(), 48u);
    const auto decoded = image_from_dib(dib);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(pixel(*decoded, 0, 0), 0xFF1E140Au);
    EXPECT_EQ(pixel(*decoded, 0, 1), 0xFFFFFFFFu);
  }
}  // namespace
#endif
