/**
 * @file src/platform/windows/clipboard.cpp
 * @brief Win32 implementation of the clipboard used for clipboard sharing.
 */
// Defines the GUIDs of the imaging component in this file.
#define INITGUID

// standard includes
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

// platform includes
// clang-format off
#include <Windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <WtsApi32.h>
#include <winrt/base.h>
// clang-format on

// local includes
#include "clipboard.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "utf_utils.h"

using namespace std::literals;

namespace platf::win_clipboard {
  namespace {
    using clipboard::format_e;
    using clipboard::read_result_t;
    using clipboard_formats::image_t;

    constexpr UINT WM_RUN_TASKS = WM_APP + 1;  ///< Tells the clipboard window that tasks are queued.
    constexpr int OPEN_ATTEMPTS = 25;  ///< How often to try while another app holds the clipboard open.
    constexpr auto OPEN_RETRY_DELAY = 20ms;  ///< Wait between two attempts.
    constexpr std::size_t MAX_TEXT_BYTES = 4 * clipboard::MAX_CLIP_BYTES;  ///< Largest text format that is read.
    constexpr std::size_t MAX_IMAGE_BYTES = clipboard_formats::MAX_PIXELS * 4 + 4096;  ///< Largest bitmap that is read.

    /**
     * @brief Registered clipboard formats.
     */
    struct formats_t {
      UINT png = RegisterClipboardFormatW(L"PNG");  ///< PNG file.
      UINT html = RegisterClipboardFormatW(L"HTML Format");  ///< HTML with a header of byte offsets.
      UINT rtf = RegisterClipboardFormatW(L"Rich Text Format");  ///< Rich Text Format.
      UINT exclude = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");  ///< Keeps content out of history and cloud.
      UINT in_history = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");  ///< DWORD 0 keeps content out of the history.
      UINT in_cloud = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");  ///< DWORD 0 keeps content off other devices.
      UINT viewer_ignore = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");  ///< Older mark of password managers.
    };

    /**
     * @brief Registered clipboard formats of this session.
     *
     * @return Formats.
     */
    const formats_t &formats() {
      static const formats_t registered;
      return registered;
    }

    /**
     * @brief Owns memory returned by the Remote Desktop Services API.
     */
    struct wts_memory_t {
      LPWSTR data = nullptr;  ///< Result buffer.
      DWORD size = 0;  ///< Size in bytes.

      wts_memory_t() = default;
      wts_memory_t(const wts_memory_t &) = delete;
      wts_memory_t &operator=(const wts_memory_t &) = delete;

      ~wts_memory_t() {
        if (data) {
          WTSFreeMemory(data);
        }
      }

      /**
       * @brief Query a property of the session this process runs in.
       *
       * @param info Property.
       * @return True on success.
       */
      bool query(WTS_INFO_CLASS info) {
        return WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, info, &data, &size) && data;
      }
    };

    /**
     * @brief Check that the desktop that receives the input is the user's.
     *
     * The logon screen, the lock screen's password prompt and User Account Control prompts are on another desktop.
     *
     * @return Access decision.
     */
    access_e input_desktop_access() {
      auto *desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
      if (!desktop) {
        // Without SYSTEM rights, the protected desktop cannot even be opened.
        return GetLastError() == ERROR_ACCESS_DENIED ? access_e::other_desktop : access_e::unknown;
      }
      std::array<wchar_t, 64> name {};
      const auto named = GetUserObjectInformationW(desktop, UOI_NAME, name.data(), sizeof(name) - sizeof(wchar_t), nullptr);
      CloseDesktop(desktop);
      if (!named) {
        return access_e::unknown;
      }
      return _wcsicmp(name.data(), L"Default") == 0 ? access_e::allowed : access_e::other_desktop;
    }

    /**
     * @brief Initializes COM on the current thread for the lifetime of the object.
     */
    struct com_scope_t {
      HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);  ///< Result; a thread that already uses COM differently is fine.

      com_scope_t() = default;
      com_scope_t(const com_scope_t &) = delete;
      com_scope_t &operator=(const com_scope_t &) = delete;

      ~com_scope_t() {
        if (SUCCEEDED(status)) {
          CoUninitialize();
        }
      }
    };

    /**
     * @brief Create the factory of the Windows Imaging Component.
     *
     * @return Factory, or null.
     */
    winrt::com_ptr<IWICImagingFactory> imaging_factory() {
      winrt::com_ptr<IWICImagingFactory> factory;
      if (const auto status = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, factory.put_void()); FAILED(status)) {
        BOOST_LOG(warning) << "clipboard: no imaging component: 0x"sv << util::hex(status).to_string_view();
        return nullptr;
      }
      return factory;
    }

    /**
     * @brief What was found on the clipboard, before conversion.
     */
    struct raw_t {
      bool opened = false;  ///< The clipboard could be opened.
      bool empty = true;  ///< It holds no formats.
      bool concealed = false;  ///< An app marked the content as a secret.
      std::optional<std::string> text;  ///< CF_UNICODETEXT bytes.
      std::optional<std::string> png;  ///< PNG file.
      std::optional<std::string> dib;  ///< CF_DIBV5 or CF_DIB bytes.
      std::optional<std::string> html;  ///< "HTML Format" bytes.
      std::optional<std::string> rtf;  ///< "Rich Text Format" bytes.
    };

    /**
     * @brief Copy a format from the open clipboard.
     *
     * @param format Clipboard format.
     * @param max_bytes Larger data is skipped.
     * @return Bytes, or nothing when unavailable.
     */
    std::optional<std::string> get_data(UINT format, std::size_t max_bytes) {
      auto *handle = GetClipboardData(format);
      if (!handle) {
        return std::nullopt;
      }
      const auto size = GlobalSize(handle);
      if (size == 0) {
        return std::nullopt;
      }
      if (size > max_bytes) {
        BOOST_LOG(warning) << "clipboard: a local copy of "sv << clipboard::format_bytes(size) << " is too large to read"sv;
        return std::nullopt;
      }
      const auto *bytes = static_cast<const char *>(GlobalLock(handle));
      if (!bytes) {
        return std::nullopt;
      }
      std::string out {bytes, size};
      GlobalUnlock(handle);
      return out;
    }

    /**
     * @brief Put a format on the open clipboard.
     *
     * @param format Clipboard format.
     * @param data Bytes.
     * @return True on success.
     */
    bool set_data(UINT format, std::string_view data) {
      auto *handle = GlobalAlloc(GMEM_MOVEABLE, std::max<std::size_t>(data.size(), 1));
      if (!handle) {
        return false;
      }
      if (auto *bytes = GlobalLock(handle)) {
        std::memcpy(bytes, data.data(), data.size());
        GlobalUnlock(handle);
        // On success the clipboard owns the memory.
        if (SetClipboardData(format, handle)) {
          return true;
        }
      }
      GlobalFree(handle);
      return false;
    }

    /**
     * @brief Copy everything that may be sent from the open clipboard.
     *
     * @param raw Receives the content.
     */
    void read_open_clipboard(raw_t &raw) {
      const auto &known = formats();
      std::vector<UINT> available;
      for (UINT format = EnumClipboardFormats(0); format; format = EnumClipboardFormats(format)) {
        available.push_back(format);
      }
      raw.empty = available.empty();
      // Formats are listed in the order in which the app added them, most important first. Windows appends its own.
      const auto index = [&available](std::initializer_list<UINT> any_of) {
        return std::ranges::find_first_of(available, any_of) - available.begin();
      };
      const auto missing = std::ssize(available);
      const auto has = [&](UINT format) {
        return index({format}) != missing;
      };

      raw.concealed = has(known.exclude) || has(known.viewer_ignore);
      if (!raw.concealed && has(known.in_history)) {
        const auto allowed = get_data(known.in_history, MAX_TEXT_BYTES);
        raw.concealed = allowed && allowed->size() >= sizeof(DWORD) && std::ranges::all_of(allowed->substr(0, sizeof(DWORD)), [](char byte) {
                          return byte == 0;
                        });
      }

      const auto text_index = index({CF_UNICODETEXT});
      const auto image_index = index({known.png, CF_DIBV5, CF_DIB, CF_BITMAP});
      const bool rich = has(known.html) || has(known.rtf);
      if (text_index != missing) {
        raw.text = get_data(CF_UNICODETEXT, MAX_TEXT_BYTES);
      }
      // An image counts only if it is the primary content: Office adds pictures of text and cell selections, and
      // Explorer adds icons of files, that nobody wants to paste.
      if (image_index != missing && !has(CF_HDROP) && (text_index == missing || (image_index < text_index && !rich))) {
        if (has(known.png)) {
          raw.png = get_data(known.png, MAX_TEXT_BYTES);
        }
        if (!raw.png) {
          raw.dib = get_data(has(CF_DIBV5) ? CF_DIBV5 : CF_DIB, MAX_IMAGE_BYTES);
        }
      }
      if (has(known.html)) {
        raw.html = get_data(known.html, MAX_TEXT_BYTES);
      }
      if (has(known.rtf)) {
        raw.rtf = get_data(known.rtf, MAX_TEXT_BYTES);
      }
    }

    /**
     * @brief Convert CF_UNICODETEXT to UTF-8 with LF line endings.
     *
     * @param bytes UTF-16 text, ended by a null character or the end of the data.
     * @return UTF-8 text.
     */
    std::string text_from_unicode(const std::string &bytes) {
      std::wstring wide(bytes.size() / sizeof(wchar_t), L'\0');
      std::memcpy(wide.data(), bytes.data(), wide.size() * sizeof(wchar_t));
      wide.resize(std::min(wide.find(L'\0'), wide.size()));
      return clipboard_formats::to_lf(utf_utils::to_utf8(wide));
    }

    /**
     * @brief A hidden window and the thread that owns it.
     *
     * Windows sends clipboard messages to a window, and the window that wrote the clipboard has to keep answering them,
     * so all clipboard calls are made on a thread that does nothing else.
     */
    class window_t {
    public:
      /**
       * @brief Start the thread and create the window.
       */
      window_t() {
        std::promise<HWND> created;
        auto window = created.get_future();
        thread = std::thread {[this, created = std::move(created)]() mutable {
          run_thread(std::move(created));
        }};
        hwnd = window.get();
      }

      /**
       * @brief Destroy the window and end the thread.
       */
      ~window_t() {
        if (hwnd) {
          PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        thread.join();
      }

      window_t(const window_t &) = delete;
      window_t &operator=(const window_t &) = delete;

      /**
       * @brief Whether the window exists.
       *
       * @return True when run() can be used.
       */
      bool valid() const {
        return hwnd != nullptr;
      }

      /**
       * @brief Handle of the window.
       *
       * @return Window, or null.
       */
      HWND handle() const {
        return hwnd;
      }

      /**
       * @brief Run a task on the window's thread and wait for it.
       *
       * The task is queued here, not passed in the message: other processes can send messages too.
       *
       * @param task Work to do.
       * @return False when the window is gone and the task did not run.
       */
      bool run(std::function<void()> task) {
        std::packaged_task<void()> packaged {std::move(task)};
        auto done = packaged.get_future();
        {
          std::lock_guard lg {mutex};
          tasks.push_back(std::move(packaged));
        }
        if (!PostMessageW(hwnd, WM_RUN_TASKS, 0, 0)) {
          BOOST_LOG(warning) << "clipboard: the clipboard window does not answer: "sv << GetLastError();
          std::lock_guard lg {mutex};
          tasks.clear();
          return false;
        }
        done.get();
        return true;
      }

      std::function<void()> changed;  ///< Called on WM_CLIPBOARDUPDATE; used on the window's thread only.

    private:
      /**
       * @brief Thread body: create the window and handle its messages until it is closed.
       *
       * @param created Receives the window, or null on failure.
       */
      void run_thread(std::promise<HWND> created) {
        platf::set_thread_name("clipboard window");
        static constexpr auto class_name = L"SunshineClipboard";
        WNDCLASSEXW window_class {};
        window_class.cbSize = sizeof(window_class);
        window_class.lpfnWndProc = &window_t::window_proc;
        window_class.hInstance = GetModuleHandleW(nullptr);
        window_class.lpszClassName = class_name;
        // Fails when the class is registered already, which is fine.
        RegisterClassExW(&window_class);
        auto *window = CreateWindowExW(0, class_name, class_name, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, window_class.hInstance, nullptr);
        if (!window) {
          BOOST_LOG(error) << "clipboard: cannot create the clipboard window: "sv << GetLastError();
          created.set_value(nullptr);
          return;
        }
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        created.set_value(window);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
          DispatchMessageW(&message);
        }
      }

      /**
       * @brief Run the queued tasks.
       */
      void run_tasks() {
        for (;;) {
          std::packaged_task<void()> task;
          {
            std::lock_guard lg {mutex};
            if (tasks.empty()) {
              return;
            }
            task = std::move(tasks.front());
            tasks.pop_front();
          }
          task();
        }
      }

      /**
       * @brief Window procedure.
       *
       * @param window Window.
       * @param message Message.
       * @param wparam First parameter.
       * @param lparam Second parameter.
       * @return Result of the message.
       */
      static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
        auto *self = reinterpret_cast<window_t *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (message) {
          case WM_RUN_TASKS:
            if (self) {
              self->run_tasks();
            }
            return 0;
          case WM_CLIPBOARDUPDATE:
            if (self && self->changed) {
              self->changed();
            }
            return 0;
          case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
          default:
            return DefWindowProcW(window, message, wparam, lparam);
        }
      }

      std::mutex mutex;  ///< Guards tasks.
      std::deque<std::packaged_task<void()>> tasks;  ///< Work for the window's thread.
      HWND hwnd = nullptr;  ///< Message-only window.
      std::thread thread;  ///< Thread that owns the window.
    };

    /**
     * @brief The clipboard of the session this process runs in.
     */
    class win32_board_t: public clipboard::board_t {
    public:
      /**
       * @brief Create the clipboard window.
       *
       * @param access Called before every read and write.
       */
      explicit win32_board_t(std::function<access_e()> access):
          access {std::move(access)} {
      }

      /**
       * @brief Whether the clipboard window exists.
       *
       * @return True when the clipboard can be used.
       */
      bool valid() const {
        return window.valid();
      }

      std::int64_t change_count() override {
        // Windows may count further changes after a write, when it adds converted formats. As long as the window still
        // owns the clipboard, the content is the one it wrote.
        if (own_count && GetClipboardOwner() == window.handle()) {
          return *own_count;
        }
        own_count.reset();
        return GetClipboardSequenceNumber();
      }

      read_result_t read() override {
        read_result_t result;
        if (!allowed("a local copy is not read"sv)) {
          result.status = read_result_t::status_e::ignored;
          return result;
        }
        raw_t raw;
        with_open_clipboard([&raw]() {
          raw.opened = true;
          read_open_clipboard(raw);
        });
        if (!raw.opened) {
          BOOST_LOG(warning) << "clipboard: another app keeps the clipboard open, a local copy is not read"sv;
          return result;
        }
        if (raw.empty) {
          return result;
        }

        // The clipboard is closed again: conversions must not keep other apps waiting.
        result.status = read_result_t::status_e::ok;
        auto &clip = result.clip;
        clip.concealed = raw.concealed;
        if (raw.text) {
          if (auto text = text_from_unicode(*raw.text); !text.empty()) {
            clip.set(format_e::text, std::move(text));
          }
        }
        if (raw.png) {
          clip.set(format_e::png, std::move(*raw.png));
        } else if (raw.dib) {
          const auto image = clipboard_formats::image_from_dib(*raw.dib);
          auto png = image ? encode_png(*image) : std::nullopt;
          if (png) {
            clip.set(format_e::png, std::move(*png));
          } else {
            BOOST_LOG(warning) << "clipboard: an image of "sv << clipboard::format_bytes(raw.dib->size()) << " cannot be converted"sv;
          }
        }
        if (raw.html) {
          if (auto html = clipboard_formats::html_from_cf_html(*raw.html)) {
            clip.set(format_e::html, std::move(*html));
          }
        }
        if (raw.rtf) {
          raw.rtf->resize(std::min(raw.rtf->find('\0'), raw.rtf->size()));
          if (!raw.rtf->empty()) {
            clip.set(format_e::rtf, std::move(*raw.rtf));
          }
        }
        return result;
      }

      bool write(const clipboard::clip_t &clip) override {
        if (!allowed("a received copy is not written"sv)) {
          return false;
        }
        // Converted before the clipboard is opened, so that it is open only for a moment.
        std::vector<std::pair<UINT, std::string>> content;
        const auto &known = formats();
        if (const auto *html = clip.get(format_e::html)) {
          content.emplace_back(known.html, clipboard_formats::html_to_cf_html(*html) + '\0');
        }
        if (const auto *rtf = clip.get(format_e::rtf)) {
          content.emplace_back(known.rtf, *rtf + '\0');
        }
        if (const auto *text = clip.get(format_e::text)) {
          const auto wide = utf_utils::from_utf8(clipboard_formats::to_crlf(*text));
          if (!wide.empty() || text->empty()) {
            content.emplace_back(CF_UNICODETEXT, std::string {reinterpret_cast<const char *>(wide.c_str()), (wide.size() + 1) * sizeof(wchar_t)});
          }
        }
        if (const auto *png = clip.get(format_e::png)) {
          content.emplace_back(known.png, *png);
          // Many apps do not read PNG.
          if (const auto image = decode_png(*png)) {
            content.emplace_back(CF_DIB, clipboard_formats::image_to_dib(*image));
          }
        }
        if (content.empty()) {
          return false;
        }

        bool opened = false;
        bool written = false;
        with_open_clipboard([&]() {
          opened = true;
          written = write_open_clipboard(content, clip.concealed);
          own_count = GetClipboardSequenceNumber();
        });
        if (!opened) {
          BOOST_LOG(warning) << "clipboard: another app keeps the clipboard open, a received copy is not written"sv;
        }
        return written;
      }

      std::string describe_access() override {
        const auto now = access();
        return "clipboard access: "s + std::string {now == access_e::allowed ? "allowed"sv : describe(now)};
      }

      bool start_watching(std::function<void()> changed) override {
        bool listening = false;
        window.run([this, &changed, &listening]() {
          window.changed = std::move(changed);
          // Adding the window a second time is not an error that matters.
          RemoveClipboardFormatListener(window.handle());
          listening = AddClipboardFormatListener(window.handle());
          if (!listening) {
            BOOST_LOG(warning) << "clipboard: Windows does not report changes: "sv << GetLastError();
            window.changed = nullptr;
          }
        });
        return listening;
      }

      void stop_watching() override {
        window.run([this]() {
          RemoveClipboardFormatListener(window.handle());
          window.changed = nullptr;
        });
      }

    private:
      /**
       * @brief Check the access and log a refusal.
       *
       * @param consequence What does not happen without access.
       * @return True when the clipboard may be used.
       */
      bool allowed(std::string_view consequence) const {
        const auto now = access();
        if (now != access_e::allowed) {
          BOOST_LOG(info) << "clipboard: "sv << describe(now) << ", "sv << consequence;
        }
        return now == access_e::allowed;
      }

      /**
       * @brief Open the clipboard on the window's thread, run a task and close it.
       *
       * Another app may hold the clipboard open for a moment, so it is tried for half a second. The wait is on the
       * calling thread: the window has to keep answering messages.
       *
       * @param task Work to do while the clipboard is open. It does not run when the clipboard cannot be opened.
       */
      void with_open_clipboard(const std::function<void()> &task) {
        for (int attempt = 0; attempt < OPEN_ATTEMPTS; ++attempt) {
          if (attempt > 0) {
            std::this_thread::sleep_for(OPEN_RETRY_DELAY);
          }
          bool opened = false;
          const auto ran = window.run([this, &task, &opened]() {
            opened = OpenClipboard(window.handle());
            if (opened) {
              task();
              CloseClipboard();
            }
          });
          if (!ran || opened) {
            return;
          }
        }
      }

      /**
       * @brief Replace the content of the open clipboard.
       *
       * @param content Formats and their bytes, most important first.
       * @param concealed Keep the content out of the clipboard history and off other devices.
       * @return True when every format was written.
       */
      static bool write_open_clipboard(const std::vector<std::pair<UINT, std::string>> &content, bool concealed) {
        if (!EmptyClipboard()) {
          return false;
        }
        const auto &known = formats();
        const std::string zero(sizeof(DWORD), '\0');
        // The marks come first: a secret must not be on the clipboard without them.
        bool ok = !concealed || (set_data(known.exclude, zero) && set_data(known.in_history, zero) && set_data(known.in_cloud, zero));
        for (const auto &[format, data] : content) {
          ok = ok && set_data(format, data);
        }
        if (!ok) {
          BOOST_LOG(warning) << "clipboard: Windows refused a received copy: "sv << GetLastError();
          EmptyClipboard();
        }
        return ok;
      }

      std::function<access_e()> access;  ///< Decides whether the clipboard may be used.
      window_t window;  ///< Window that makes the clipboard calls.
      std::optional<std::int64_t> own_count;  ///< Change counter of the last write while the window owns the clipboard.
    };
  }  // namespace

  access_e current_access() {
    wts_memory_t state;
    if (!state.query(WTSConnectState) || state.size < sizeof(WTS_CONNECTSTATE_CLASS)) {
      return access_e::unknown;
    }
    if (*reinterpret_cast<const WTS_CONNECTSTATE_CLASS *>(state.data) != WTSActive) {
      return access_e::inactive_session;
    }
    wts_memory_t user;
    if (!user.query(WTSUserName)) {
      return access_e::unknown;
    }
    if (user.data[0] == L'\0') {
      return access_e::no_user;
    }
    wts_memory_t info;
    if (!info.query(WTSSessionInfoEx) || info.size < sizeof(WTSINFOEXW)) {
      return access_e::unknown;
    }
    const auto &details = *reinterpret_cast<const WTSINFOEXW *>(info.data);
    if (details.Level != 1) {
      return access_e::unknown;
    }
    switch (static_cast<DWORD>(details.Data.WTSInfoExLevel1.SessionFlags)) {
      case WTS_SESSIONSTATE_UNLOCK:
        return input_desktop_access();
      case WTS_SESSIONSTATE_LOCK:
        return access_e::locked;
      default:
        return access_e::unknown;
    }
  }

  std::string_view describe(access_e access) {
    switch (access) {
      case access_e::allowed:
        return "the clipboard may be used"sv;
      case access_e::inactive_session:
        return "another session is active"sv;
      case access_e::no_user:
        return "nobody is logged on"sv;
      case access_e::locked:
        return "the session is locked"sv;
      case access_e::other_desktop:
        return "a protected desktop is shown"sv;
      case access_e::unknown:
        break;
    }
    return "the state of the session is unknown"sv;
  }

  std::optional<std::string> encode_png(const image_t &image) {
    const com_scope_t com;
    const auto factory = imaging_factory();
    if (!factory) {
      return std::nullopt;
    }
    winrt::com_ptr<IStream> stream;
    winrt::com_ptr<IWICBitmapEncoder> encoder;
    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.put())) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put())) ||
        FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(frame.put(), nullptr)) ||
        FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(image.width, image.height))) {
      return std::nullopt;
    }
    const auto wanted = image.has_alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    auto format = wanted;
    if (FAILED(frame->SetPixelFormat(&format)) || !IsEqualGUID(format, wanted)) {
      return std::nullopt;
    }
    const std::size_t pixel_size = image.has_alpha ? 4 : 3;
    std::vector<BYTE> row(image.width * pixel_size);
    for (std::size_t y = 0; y < image.height; ++y) {
      const auto *in = image.pixels.data() + y * image.width * 4;
      for (std::size_t x = 0; x < image.width; ++x) {
        std::memcpy(row.data() + x * pixel_size, in + x * 4, pixel_size);
      }
      if (FAILED(frame->WritePixels(1, static_cast<UINT>(row.size()), static_cast<UINT>(row.size()), row.data()))) {
        return std::nullopt;
      }
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
      return std::nullopt;
    }
    STATSTG stat {};
    HGLOBAL memory = nullptr;
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || FAILED(GetHGlobalFromStream(stream.get(), &memory))) {
      return std::nullopt;
    }
    const auto *bytes = static_cast<const char *>(GlobalLock(memory));
    if (!bytes) {
      return std::nullopt;
    }
    std::string out {bytes, static_cast<std::size_t>(stat.cbSize.QuadPart)};
    GlobalUnlock(memory);
    return out;
  }

  std::optional<image_t> decode_png(std::string_view png) {
    const com_scope_t com;
    const auto factory = imaging_factory();
    if (!factory) {
      return std::nullopt;
    }
    winrt::com_ptr<IWICStream> stream;
    winrt::com_ptr<IWICBitmapDecoder> decoder;
    winrt::com_ptr<IWICBitmapFrameDecode> frame;
    image_t image;
    // The data comes from another machine, so only the PNG decoder of Windows may see it, whatever the data claims to be.
    if (FAILED(factory->CreateStream(stream.put())) ||
        FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE *>(const_cast<char *>(png.data())), static_cast<DWORD>(png.size()))) ||
        FAILED(CoCreateInstance(CLSID_WICPngDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_IWICBitmapDecoder, decoder.put_void())) ||
        FAILED(decoder->Initialize(stream.get(), WICDecodeMetadataCacheOnDemand)) ||
        FAILED(decoder->GetFrame(0, frame.put())) ||
        FAILED(frame->GetSize(&image.width, &image.height)) ||
        image.width == 0 || image.height == 0 ||
        static_cast<std::uint64_t>(image.width) * image.height > clipboard_formats::MAX_PIXELS) {
      return std::nullopt;
    }
    winrt::com_ptr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(converter.put())) ||
        FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
      return std::nullopt;
    }
    const auto stride = image.width * 4;
    image.pixels.resize(static_cast<std::size_t>(stride) * image.height);
    if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(image.pixels.size()), image.pixels.data()))) {
      return std::nullopt;
    }
    for (std::size_t i = 3; i < image.pixels.size() && !image.has_alpha; i += 4) {
      image.has_alpha = image.pixels[i] != 255;
    }
    return image;
  }

  std::unique_ptr<clipboard::board_t> make_clipboard_with(std::function<access_e()> access) {
    auto board = std::make_unique<win32_board_t>(std::move(access));
    if (!board->valid()) {
      return nullptr;
    }
    return board;
  }
}  // namespace platf::win_clipboard

namespace platf {
  std::unique_ptr<clipboard::board_t> make_clipboard() {
    return win_clipboard::make_clipboard_with(win_clipboard::current_access);
  }
}  // namespace platf
