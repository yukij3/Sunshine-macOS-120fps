/**
 * @file tests/unit/platform/windows/test_clipboard.cpp
 * @brief Test the Win32 clipboard used for clipboard sharing.
 *
 * Windows has one clipboard per session, so the tests that change it run only when SUNSHINE_TEST_CLIPBOARD is set, as
 * it is in CI.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <atomic>
  #include <chrono>
  #include <cstdlib>
  #include <cstring>
  #include <future>
  #include <iostream>
  #include <string>
  #include <thread>
  #include <utility>
  #include <vector>

  // platform includes
  #include <Windows.h>

  // local includes
  #include "src/platform/windows/clipboard.h"

namespace {
  using namespace std::chrono_literals;
  using clipboard::clip_t;
  using clipboard::format_e;
  using platf::win_clipboard::access_e;
  using status_e = clipboard::read_result_t::status_e;
  using content_t = std::vector<std::pair<UINT, std::string>>;  ///< Formats and bytes.

  /**
   * @brief Look up a registered format.
   *
   * @param name Format name.
   * @return Format.
   */
  UINT format(const wchar_t *name) {
    return RegisterClipboardFormatW(name);
  }

  /**
   * @brief Bytes of a null-terminated UTF-16 text.
   *
   * @param text Text.
   * @return Bytes, including the null character.
   */
  std::string unicode(const std::wstring &text) {
    return {reinterpret_cast<const char *>(text.c_str()), (text.size() + 1) * sizeof(wchar_t)};
  }

  /**
   * @brief Open the clipboard like another app, with a few attempts.
   *
   * @return True when it is open.
   */
  bool open() {
    for (int i = 0; i < 100; ++i) {
      if (OpenClipboard(nullptr)) {
        return true;
      }
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  /**
   * @brief Copy something like another app.
   *
   * @param content Formats and bytes, in the order in which they are added.
   */
  void copy(const content_t &content) {
    ASSERT_TRUE(open());
    EmptyClipboard();
    for (const auto &[id, data] : content) {
      auto *memory = GlobalAlloc(GMEM_MOVEABLE, data.size());
      std::memcpy(GlobalLock(memory), data.data(), data.size());
      GlobalUnlock(memory);
      EXPECT_NE(SetClipboardData(id, memory), nullptr) << "format " << id << ", error " << GetLastError();
    }
    CloseClipboard();
  }

  /**
   * @brief Paste like another app.
   *
   * @param id Format.
   * @return Bytes, or an empty string when the format is missing. Windows may round the size up.
   */
  std::string paste(UINT id) {
    std::string out;
    if (open()) {
      if (auto *memory = GetClipboardData(id)) {
        out.assign(static_cast<const char *>(GlobalLock(memory)), GlobalSize(memory));
        GlobalUnlock(memory);
      }
      CloseClipboard();
    }
    return out;
  }

  /**
   * @brief Build a small image with a transparent pixel.
   *
   * @return Image of 2 by 1 pixels.
   */
  platf::clipboard_formats::image_t small_image() {
    platf::clipboard_formats::image_t image;
    image.width = 2;
    image.height = 1;
    image.has_alpha = true;
    image.pixels = {10, 20, 30, 255, 40, 50, 60, 0};
    return image;
  }

  /**
   * @brief Uses the clipboard of the session when the environment allows it.
   */
  struct WindowsClipboardTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      if (!std::getenv("SUNSHINE_TEST_CLIPBOARD")) {
        GTEST_SKIP() << "SUNSHINE_TEST_CLIPBOARD is not set, leaving the clipboard alone";
      }
      board = platf::win_clipboard::make_clipboard_with([this]() {
        return access.load();
      });
      ASSERT_TRUE(board);
    }

    std::atomic<access_e> access {access_e::allowed};  ///< Access decision.
    std::unique_ptr<clipboard::board_t> board;  ///< Clipboard under test.
  };

  TEST(WindowsClipboardAccessTest, ReportsTheStateOfTheSession) {
    const auto access = platf::win_clipboard::current_access();
    std::cout << "Clipboard access here: " << platf::win_clipboard::describe(access) << std::endl;
    if (const char *expected = std::getenv("SUNSHINE_TEST_CLIPBOARD_ACCESS")) {
      EXPECT_EQ(platf::win_clipboard::describe(access), expected);
    }
    for (auto other : {access_e::inactive_session, access_e::no_user, access_e::locked, access_e::other_desktop, access_e::unknown}) {
      EXPECT_NE(platf::win_clipboard::describe(other), platf::win_clipboard::describe(access_e::allowed));
    }
  }

  TEST(WindowsClipboardImageTest, EncodesAndDecodesPng) {
    const auto image = small_image();
    const auto png = platf::win_clipboard::encode_png(image);
    ASSERT_TRUE(png);
    EXPECT_TRUE(png->starts_with("\x89PNG\r\n\x1A\n"));
    const auto decoded = platf::win_clipboard::decode_png(*png);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->width, 2u);
    EXPECT_EQ(decoded->height, 1u);
    EXPECT_TRUE(decoded->has_alpha);
    EXPECT_EQ(decoded->pixels, image.pixels);

    auto opaque = image;
    opaque.has_alpha = false;
    opaque.pixels[7] = 255;
    const auto opaque_png = platf::win_clipboard::encode_png(opaque);
    ASSERT_TRUE(opaque_png);
    const auto opaque_decoded = platf::win_clipboard::decode_png(*opaque_png);
    ASSERT_TRUE(opaque_decoded);
    EXPECT_FALSE(opaque_decoded->has_alpha);
    EXPECT_EQ(opaque_decoded->pixels, opaque.pixels);
  }

  TEST(WindowsClipboardImageTest, RejectsDataThatIsNotPng) {
    EXPECT_FALSE(platf::win_clipboard::decode_png(""));
    EXPECT_FALSE(platf::win_clipboard::decode_png("not a picture"));
    auto png = platf::win_clipboard::encode_png(small_image());
    ASSERT_TRUE(png);
    EXPECT_FALSE(platf::win_clipboard::decode_png(png->substr(0, 30)));
  }

  TEST_F(WindowsClipboardTest, StaysAwayWithoutAccess) {
    copy({{CF_UNICODETEXT, unicode(L"private")}});
    clip_t clip;
    clip.set(format_e::text, "intruder");
    for (auto denied : {access_e::inactive_session, access_e::no_user, access_e::locked, access_e::other_desktop, access_e::unknown}) {
      access = denied;
      const auto result = board->read();
      EXPECT_EQ(result.status, status_e::ignored);
      EXPECT_TRUE(result.clip.items.empty());
      EXPECT_FALSE(board->write(clip));
      EXPECT_NE(board->describe_access(), "clipboard access: allowed");
    }
    EXPECT_TRUE(paste(CF_UNICODETEXT).starts_with(unicode(L"private")));
    access = access_e::allowed;
    EXPECT_EQ(board->describe_access(), "clipboard access: allowed");
    EXPECT_EQ(*board->read().clip.get(format_e::text), "private");
  }

  TEST_F(WindowsClipboardTest, ReadsWhatAppsCopy) {
    const auto cf_html = platf::clipboard_formats::html_to_cf_html("<b>\xC3\xA9</b>");
    copy({
      {format(L"HTML Format"), cf_html + '\0'},
      {format(L"Rich Text Format"), std::string("{\\rtf1 x}\0", 10)},
      {CF_UNICODETEXT, unicode(L"\u00E9\r\nline \U0001F600")},
    });
    const auto result = board->read();
    ASSERT_EQ(result.status, status_e::ok);
    EXPECT_FALSE(result.clip.concealed);
    ASSERT_EQ(result.clip.items.size(), 3u) << result.clip.summary();
    EXPECT_EQ(*result.clip.get(format_e::text), "\xC3\xA9\nline \xF0\x9F\x98\x80");
    EXPECT_EQ(*result.clip.get(format_e::html), "<html><head><meta charset=\"utf-8\"></head><body><b>\xC3\xA9</b></body></html>");
    EXPECT_EQ(*result.clip.get(format_e::rtf), "{\\rtf1 x}");
  }

  TEST_F(WindowsClipboardTest, ReadsBitmapsAsPng) {
    auto image = small_image();
    image.has_alpha = false;
    image.pixels[7] = 255;
    copy({{CF_DIB, platf::clipboard_formats::image_to_dib(image)}});
    const auto result = board->read();
    ASSERT_EQ(result.status, status_e::ok);
    ASSERT_EQ(result.clip.items.size(), 1u) << result.clip.summary();
    const auto decoded = platf::win_clipboard::decode_png(*result.clip.get(format_e::png));
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->pixels, image.pixels);

    // A PNG is passed on as it is, whatever bitmap comes with it.
    copy({{format(L"PNG"), "\x89PNG original"}, {CF_DIB, platf::clipboard_formats::image_to_dib(image)}});
    const auto original = board->read();
    ASSERT_TRUE(original.clip.get(format_e::png));
    EXPECT_TRUE(original.clip.get(format_e::png)->starts_with("\x89PNG original"));
  }

  TEST_F(WindowsClipboardTest, SkipsPicturesOfText) {
    const auto dib = platf::clipboard_formats::image_to_dib(small_image());
    // Office adds a picture of the selection, Explorer the icon of a file.
    copy({{CF_DIB, dib}, {format(L"Rich Text Format"), std::string("{\\rtf1 x}\0", 10)}, {CF_UNICODETEXT, unicode(L"cell")}});
    EXPECT_EQ(board->read().clip.get(format_e::png), nullptr);
    copy({{CF_UNICODETEXT, unicode(L"text first")}, {CF_DIB, dib}});
    EXPECT_EQ(board->read().clip.get(format_e::png), nullptr);

    // DROPFILES with no files.
    std::string files(22, '\0');
    files[0] = 20;
    copy({{CF_HDROP, files}, {CF_DIB, dib}});
    EXPECT_EQ(board->read().clip.get(format_e::png), nullptr);

    // A browser adds the address of a copied picture.
    copy({{CF_DIB, dib}, {CF_UNICODETEXT, unicode(L"https://example.com/picture")}});
    EXPECT_NE(board->read().clip.get(format_e::png), nullptr);
  }

  TEST_F(WindowsClipboardTest, RecognizesSecrets) {
    const std::string zero(4, '\0');
    const std::string one("\1\0\0\0", 4);
    const auto concealed = [this](const wchar_t *mark, const std::string &value) {
      copy({{CF_UNICODETEXT, unicode(L"secret")}, {format(mark), value}});
      return board->read().clip.concealed;
    };
    EXPECT_TRUE(concealed(L"ExcludeClipboardContentFromMonitorProcessing", zero));
    EXPECT_TRUE(concealed(L"CanIncludeInClipboardHistory", zero));
    EXPECT_TRUE(concealed(L"Clipboard Viewer Ignore", one));
    EXPECT_FALSE(concealed(L"CanIncludeInClipboardHistory", one));
  }

  TEST_F(WindowsClipboardTest, WritesFormatsThatAppsRead) {
    clip_t clip;
    clip.set(format_e::text, "a\nb \xE2\x82\xAC");
    clip.set(format_e::html, "<i>a</i>");
    clip.set(format_e::rtf, "{\\rtf1 a}");
    ASSERT_TRUE(board->write(clip));
    EXPECT_TRUE(paste(CF_UNICODETEXT).starts_with(unicode(L"a\r\nb \u20AC")));
    EXPECT_NE(paste(format(L"HTML Format")).find("<!--StartFragment--><i>a</i><!--EndFragment-->"), std::string::npos);
    EXPECT_TRUE(paste(format(L"Rich Text Format")).starts_with(std::string("{\\rtf1 a}\0", 10)));
    EXPECT_FALSE(IsClipboardFormatAvailable(format(L"ExcludeClipboardContentFromMonitorProcessing")));

    clip_t picture;
    picture.set(format_e::png, *platf::win_clipboard::encode_png(small_image()));
    picture.concealed = true;
    ASSERT_TRUE(board->write(picture));
    EXPECT_FALSE(IsClipboardFormatAvailable(CF_UNICODETEXT));
    EXPECT_TRUE(paste(format(L"PNG")).starts_with(*picture.get(format_e::png)));
    const auto dib = platf::clipboard_formats::image_from_dib(paste(CF_DIB));
    ASSERT_TRUE(dib);
    EXPECT_EQ(dib->pixels, (std::vector<std::uint8_t> {10, 20, 30, 255, 255, 255, 255, 255}));
    for (const auto *mark : {L"ExcludeClipboardContentFromMonitorProcessing", L"CanIncludeInClipboardHistory", L"CanUploadToCloudClipboard"}) {
      EXPECT_TRUE(paste(format(mark)).starts_with(std::string(4, '\0')));
      EXPECT_TRUE(IsClipboardFormatAvailable(format(mark)));
    }
    EXPECT_TRUE(board->read().clip.concealed);

    EXPECT_FALSE(board->write(clip_t {}));
  }

  TEST_F(WindowsClipboardTest, DoesNotEchoReceivedClips) {
    clipboard::sync_state_t state {*board};
    state.activate();
    clip_t clip;
    // The HTML reads back differently than it was written, so the content alone would not reveal the echo.
    clip.set(format_e::html, "<meta charset='utf-8'><i>a</i>");
    clip.set(format_e::text, "a");
    ASSERT_EQ(state.apply(clip), clipboard::ack_e::applied);
    EXPECT_FALSE(state.poll());
    // Another app that pastes an older format makes Windows convert the text.
    EXPECT_FALSE(paste(CF_TEXT).empty());
    EXPECT_FALSE(state.poll());

    copy({{CF_UNICODETEXT, unicode(L"local")}});
    ASSERT_TRUE(state.poll());
    const auto captured = state.capture(false);
    ASSERT_TRUE(captured.clip);
    EXPECT_EQ(*captured.clip->get(format_e::text), "local");
  }

  TEST_F(WindowsClipboardTest, ReportsChangesWhileWatching) {
    std::atomic<int> reports = 0;
    ASSERT_TRUE(board->start_watching([&reports]() {
      ++reports;
    }));
    const auto wait_for_report = [&reports](int before) {
      for (int i = 0; i < 200 && reports == before; ++i) {
        std::this_thread::sleep_for(10ms);
      }
      return reports > before;
    };
    std::this_thread::sleep_for(100ms);
    const auto count = board->change_count();
    const int before = reports;
    copy({{CF_UNICODETEXT, unicode(L"watched")}});
    EXPECT_TRUE(wait_for_report(before));
    EXPECT_NE(board->change_count(), count);

    board->stop_watching();
    const int after = reports;
    copy({{CF_UNICODETEXT, unicode(L"not watched")}});
    std::this_thread::sleep_for(200ms);
    EXPECT_EQ(reports, after);
  }

  TEST_F(WindowsClipboardTest, WaitsForAppsThatHoldTheClipboard) {
    copy({{CF_UNICODETEXT, unicode(L"busy")}});
    std::promise<void> release;
    const auto hold = [](std::future<void> released, std::chrono::milliseconds time) {
      std::promise<void> opened;
      auto ready = opened.get_future();
      std::thread holder {[time, released = std::move(released), opened = std::move(opened)]() mutable {
        EXPECT_TRUE(open());
        opened.set_value();
        released.wait_for(time);
        CloseClipboard();
      }};
      ready.get();
      return holder;
    };
    auto holder = hold(release.get_future(), 150ms);
    EXPECT_EQ(board->read().status, status_e::ok);
    holder.join();

    release = {};
    holder = hold(release.get_future(), 30s);
    EXPECT_EQ(board->read().status, status_e::empty);
    clip_t clip;
    clip.set(format_e::text, "x");
    EXPECT_FALSE(board->write(clip));
    // The session is locked while the board waits for the other app.
    std::thread locker {[this]() {
      std::this_thread::sleep_for(100ms);
      access = access_e::locked;
    }};
    EXPECT_EQ(board->read().status, status_e::ignored);
    locker.join();
    release.set_value();
    holder.join();
    EXPECT_TRUE(paste(CF_UNICODETEXT).starts_with(unicode(L"busy")));
  }
}  // namespace
#endif
