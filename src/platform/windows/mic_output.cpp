/**
 * @file src/platform/windows/mic_output.cpp
 * @brief WASAPI output that plays a paired client's microphone into an audio device the user chose.
 *
 * Windows apps can record only from a capture device, and only a driver can add one. This output plays into the
 * speaker side of a virtual audio cable that is already installed; apps record from the cable's other end.
 */
// Defines the GUIDs of the audio interfaces in this file.
#define INITGUID

// standard includes
#include <array>
#include <atomic>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

// platform includes
// clang-format off
#include <Audioclient.h>
#include <avrt.h>
#include <combaseapi.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <winrt/base.h>
// clang-format on

// local includes
#include "audio.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/microphone.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::mic_output {
  namespace {
    constexpr REFERENCE_TIME BUFFER_DURATION = 20 * 10000;  ///< Requested device buffer: 20 ms in units of 100 ns.
    constexpr DWORD DEVICE_TIMEOUT_MS = 2000;  ///< A device that asks for no audio for this long has failed.

    /**
     * @brief Describe a failed call.
     *
     * @param call Function name.
     * @param status Result.
     * @return Text for logs.
     */
    std::string failure(std::string_view call, HRESULT status) {
      return std::string {call} + " failed: 0x"s + std::string {util::hex(status).to_string_view()};
    }

    /**
     * @brief Owns an event object.
     */
    struct event_t {
      HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);  ///< Auto-reset event.

      event_t() = default;
      event_t(const event_t &) = delete;
      event_t &operator=(const event_t &) = delete;

      ~event_t() {
        if (handle) {
          CloseHandle(handle);
        }
      }
    };

    /**
     * @brief Forwards every change of the audio devices to a callback.
     */
    class device_listener_t: public winrt::implements<device_listener_t, IMMNotificationClient> {
    public:
      /**
       * @brief Set or clear the callback. No call is in progress after this returns.
       *
       * @param callback Called from a system thread, or empty.
       */
      void set(std::function<void()> callback) {
        std::lock_guard lg {mutex};
        changed = std::move(callback);
      }

      HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        return notify();
      }

      HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        return notify();
      }

      HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        return notify();
      }

      HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        return flow == eRender && role == eConsole ? notify() : S_OK;
      }

      HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
      }

      /**
       * @brief Call the callback.
       *
       * @return S_OK.
       */
      HRESULT notify() {
        std::lock_guard lg {mutex};
        if (changed) {
          changed();
        }
        return S_OK;
      }

    private:
      std::mutex mutex;  ///< Guards the callback.
      std::function<void()> changed;  ///< Change notification.
    };

    /**
     * @brief WASAPI output for the microphone passthrough.
     */
    class wasapi_output_t: public microphone::output_t {
    public:
      /**
       * @brief Create the output.
       *
       * @param device Endpoint ID or name of the target.
       */
      explicit wasapi_output_t(std::string device):
          spec {std::move(device)} {
        // Calls come from threads that do not initialize COM themselves.
        if (FAILED(CoIncrementMTAUsage(&com_usage))) {
          com_usage = nullptr;
        }
        if (const auto status = CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, device_enum.put_void()); FAILED(status)) {
          BOOST_LOG(error) << "microphone: "sv << failure("CoCreateInstance(MMDeviceEnumerator)"sv, status);
        }
      }

      /**
       * @brief Stop playing and watching.
       */
      ~wasapi_output_t() override {
        stop();
        unwatch();
        device_enum = nullptr;
        listener = nullptr;
        if (com_usage) {
          CoDecrementMTAUsage(com_usage);
        }
      }

      wasapi_output_t(const wasapi_output_t &) = delete;
      wasapi_output_t &operator=(const wasapi_output_t &) = delete;

      std::string describe() const override {
        return spec;
      }

      void watch(std::function<void()> changed) override {
        if (!device_enum || watching) {
          return;
        }
        listener->set(std::move(changed));
        if (const auto status = device_enum->RegisterEndpointNotificationCallback(listener.get()); FAILED(status)) {
          BOOST_LOG(warning) << "microphone: cannot watch the audio devices: "sv << failure("RegisterEndpointNotificationCallback"sv, status);
          listener->set(nullptr);
          return;
        }
        watching = true;
      }

      void unwatch() override {
        if (!std::exchange(watching, false)) {
          return;
        }
        device_enum->UnregisterEndpointNotificationCallback(listener.get());
        listener->set(nullptr);
      }

      microphone::target_status_t status() override {
        // Windows does not tell whether an app records from the other end of the cable, so audio is always wanted.
        return {.present = target().has_value(), .demand = true};
      }

      bool start(microphone::jitter_buffer_t &buffer, std::string &error) override {
        stop();
        const auto id = target();
        if (!id) {
          error = "device not found";
          return false;
        }
        if (is_captured(*id)) {
          error = "Sunshine streams the sound of this device, so the client would hear itself";
          return false;
        }
        failed = false;
        std::promise<std::string> started;
        auto result = started.get_future();
        player = std::thread {[this, id = *id, &buffer, started = std::move(started)]() mutable {
          play(id, buffer, std::move(started));
        }};
        error = result.get();
        if (!error.empty()) {
          player.join();
          return false;
        }
        current = *id;
        return true;
      }

      void stop() override {
        if (player.joinable()) {
          SetEvent(stop_requested.handle);
          player.join();
        }
        // The player may have ended on its own before it saw the request.
        ResetEvent(stop_requested.handle);
        current.reset();
      }

      bool running_on_target() override {
        return current && !failed && target() == current && !is_captured(*current);
      }

    private:
      /**
       * @brief Resolve the target device.
       *
       * @return Endpoint ID, or nothing.
       */
      std::optional<std::wstring> target() const {
        return device_enum ? audio::find_render_endpoint(device_enum.get(), spec) : std::nullopt;
      }

      /**
       * @brief Whether Sunshine captures, or may capture, the sound of a device for the stream.
       *
       * @param id Endpoint ID.
       * @return True for the default output device and for the devices that the audio settings name.
       */
      bool is_captured(const std::wstring &id) const {
        winrt::com_ptr<IMMDevice> device;
        LPWSTR default_id = nullptr;
        if (SUCCEEDED(device_enum->GetDefaultAudioEndpoint(eRender, eConsole, device.put())) && SUCCEEDED(device->GetId(&default_id))) {
          const bool same = id == default_id;
          CoTaskMemFree(default_id);
          if (same) {
            return true;
          }
        }
        for (const auto &sink : {config::audio.sink, config::audio.virtual_sink}) {
          if (!sink.empty() && audio::find_render_endpoint(device_enum.get(), sink) == id) {
            return true;
          }
        }
        return false;
      }

      /**
       * @brief Open a device for 48 kHz mono float samples. Windows converts them to the format of the device.
       *
       * @param id Endpoint ID.
       * @param wanted Event that the device sets when it needs audio.
       * @param client Receives the audio client.
       * @param render Receives the service that takes the samples.
       * @return Empty on success, otherwise the reason.
       */
      std::string open(const std::wstring &id, HANDLE wanted, winrt::com_ptr<IAudioClient> &client, winrt::com_ptr<IAudioRenderClient> &render) const {
        winrt::com_ptr<IMMDevice> device;
        if (const auto status = device_enum->GetDevice(id.c_str(), device.put()); FAILED(status)) {
          return failure("GetDevice"sv, status);
        }
        if (const auto status = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, client.put_void()); FAILED(status)) {
          return failure("Activate"sv, status);
        }
        WAVEFORMATEX format {};
        format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        format.nChannels = 1;
        format.nSamplesPerSec = microphone::SAMPLE_RATE;
        format.wBitsPerSample = 32;
        format.nBlockAlign = sizeof(float);
        format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (const auto status = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, BUFFER_DURATION, 0, &format, nullptr); FAILED(status)) {
          return failure("IAudioClient::Initialize"sv, status);
        }
        if (const auto status = client->SetEventHandle(wanted); FAILED(status)) {
          return failure("SetEventHandle"sv, status);
        }
        if (const auto status = client->GetService(IID_IAudioRenderClient, render.put_void()); FAILED(status)) {
          return failure("GetService"sv, status);
        }
        return {};
      }

      /**
       * @brief Fill the free part of the device buffer.
       *
       * @param client Audio client.
       * @param render Service that takes the samples.
       * @param buffer Samples to play.
       * @return Result of the first call that failed, or S_OK.
       */
      static HRESULT fill(IAudioClient &client, IAudioRenderClient &render, microphone::jitter_buffer_t &buffer) {
        UINT32 size = 0;
        UINT32 queued = 0;
        if (const auto status = client.GetBufferSize(&size); FAILED(status)) {
          return status;
        }
        if (const auto status = client.GetCurrentPadding(&queued); FAILED(status)) {
          return status;
        }
        const auto frames = size - queued;
        if (frames == 0) {
          return S_OK;
        }
        BYTE *data = nullptr;
        if (const auto status = render.GetBuffer(frames, &data); FAILED(status)) {
          return status;
        }
        buffer.read(reinterpret_cast<float *>(data), frames);
        return render.ReleaseBuffer(frames, 0);
      }

      /**
       * @brief Thread body: play until stop() or until the device fails.
       *
       * @param id Endpoint ID.
       * @param buffer Samples to play.
       * @param started Receives an empty text once the device runs, otherwise the reason why it does not.
       */
      void play(const std::wstring &id, microphone::jitter_buffer_t &buffer, std::promise<std::string> started) {
        platf::set_thread_name("microphone output");
        const event_t wanted;
        winrt::com_ptr<IAudioClient> client;
        winrt::com_ptr<IAudioRenderClient> render;
        auto error = open(id, wanted.handle, client, render);
        if (error.empty()) {
          if (const auto status = client->Start(); FAILED(status)) {
            error = failure("IAudioClient::Start"sv, status);
          }
        }
        const bool running = error.empty();
        started.set_value(std::move(error));
        if (!running) {
          return;
        }

        DWORD task_index = 0;
        auto *priority = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
        const std::array<HANDLE, 2> events {stop_requested.handle, wanted.handle};
        for (;;) {
          const auto signal = WaitForMultipleObjects(static_cast<DWORD>(events.size()), events.data(), FALSE, DEVICE_TIMEOUT_MS);
          if (signal == WAIT_OBJECT_0) {
            break;
          }
          const auto status = signal == WAIT_OBJECT_0 + 1 ? fill(*client, *render, buffer) : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
          if (FAILED(status)) {
            BOOST_LOG(warning) << "microphone: the output device stopped: 0x"sv << util::hex(status).to_string_view();
            failed = true;
            listener->notify();
            break;
          }
        }
        client->Stop();
        if (priority) {
          AvRevertMmThreadCharacteristics(priority);
        }
      }

      std::string spec;  ///< Configured target.
      CO_MTA_USAGE_COOKIE com_usage = nullptr;  ///< Keeps COM available to every thread that calls this object.
      winrt::com_ptr<IMMDeviceEnumerator> device_enum;  ///< Device enumerator, or null.
      winrt::com_ptr<device_listener_t> listener = winrt::make_self<device_listener_t>();  ///< Receives device changes.
      bool watching = false;  ///< The listener is registered.
      event_t stop_requested;  ///< Ends the player.
      std::thread player;  ///< Thread that feeds the device.
      std::optional<std::wstring> current;  ///< Endpoint the player runs on.
      std::atomic<bool> failed {false};  ///< The player ended because the device failed.
    };
  }  // namespace
}  // namespace platf::mic_output

namespace platf {
  std::unique_ptr<microphone::output_t> make_microphone_output(const std::string &device) {
    if (device.empty()) {
      // There is no device that is safe to guess: playing a microphone through speakers causes an echo.
      BOOST_LOG(debug) << "microphone: mic_device is not set"sv;
      return nullptr;
    }
    return std::make_unique<mic_output::wasapi_output_t>(device);
  }
}  // namespace platf
