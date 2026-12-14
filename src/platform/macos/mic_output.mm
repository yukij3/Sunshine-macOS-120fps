/**
 * @file src/platform/macos/mic_output.mm
 * @brief Definitions for the CoreAudio output that plays a paired client's microphone.
 *
 * The default target is the hidden "Sunshine Microphone Feed" device of the Sunshine Microphone driver, which loops
 * what is played into it to the visible "Sunshine Microphone" input. The output runs only while the client sends
 * audio, and the client is asked to send only while some app records from the visible device.
 */
// standard includes
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <vector>

// platform includes
#include <Block.h>
#include <dispatch/dispatch.h>

// local includes
#include "mic_output.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/microphone.h"
#include "src/platform/common.h"
#include "src/platform/macos/coreaudio_helpers.h"

using namespace std::literals;

namespace platf::mic_output {
  namespace {
    /**
     * @brief Convert a CoreFoundation string to UTF-8.
     *
     * @param text String, may be null.
     * @return UTF-8 text.
     */
    std::string to_string(CFStringRef text) {
      if (!text) {
        return {};
      }
      if (const char *fast = CFStringGetCStringPtr(text, kCFStringEncodingUTF8)) {
        return fast;
      }
      const auto size = CFStringGetMaximumSizeForEncoding(CFStringGetLength(text), kCFStringEncodingUTF8) + 1;
      std::string out(static_cast<std::size_t>(size), '\0');
      if (!CFStringGetCString(text, out.data(), size, kCFStringEncodingUTF8)) {
        return {};
      }
      out.resize(std::char_traits<char>::length(out.c_str()));
      return out;
    }

    /**
     * @brief Read a string property of an audio object.
     *
     * @param object Audio object.
     * @param selector Property, such as kAudioObjectPropertyName or kAudioDevicePropertyDeviceUID.
     * @return UTF-8 value, empty when unavailable.
     */
    std::string string_property(AudioObjectID object, AudioObjectPropertySelector selector) {
      AudioObjectPropertyAddress address {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      CFStringRef value = nullptr;
      UInt32 size = sizeof(value);
      if (AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) != noErr || !value) {
        return {};
      }
      auto out = to_string(value);
      CFRelease(value);
      return out;
    }

    /**
     * @brief Look up a device by UID, including hidden devices.
     *
     * @param uid Device UID.
     * @return Device, or kAudioObjectUnknown.
     */
    AudioObjectID device_by_uid(const std::string &uid) {
      CFStringRef cf_uid = CFStringCreateWithCString(kCFAllocatorDefault, uid.c_str(), kCFStringEncodingUTF8);
      if (!cf_uid) {
        return kAudioObjectUnknown;
      }
      AudioObjectPropertyAddress address {kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      AudioObjectID device = kAudioObjectUnknown;
      UInt32 size = sizeof(device);
      auto status = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(cf_uid), &cf_uid, &size, &device);
      CFRelease(cf_uid);
      return status == noErr ? device : kAudioObjectUnknown;
    }

    /**
     * @brief List the visible audio devices.
     *
     * @return Device IDs.
     */
    std::vector<AudioObjectID> all_devices() {
      AudioObjectPropertyAddress address {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      UInt32 size = 0;
      if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, nullptr, &size) != noErr) {
        return {};
      }
      std::vector<AudioObjectID> devices(size / sizeof(AudioObjectID));
      if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, nullptr, &size, devices.data()) != noErr) {
        return {};
      }
      devices.resize(size / sizeof(AudioObjectID));
      return devices;
    }

    /**
     * @brief Read a UInt32 property of an audio object.
     *
     * @param object Audio object.
     * @param selector Property, such as kAudioDevicePropertyDeviceIsAlive.
     * @return Value, 0 when unavailable.
     */
    UInt32 uint_property(AudioObjectID object, AudioObjectPropertySelector selector) {
      AudioObjectPropertyAddress address {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      UInt32 value = 0;
      UInt32 size = sizeof(value);
      return AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &value) == noErr ? value : 0;
    }

    /**
     * @brief Read kAudioDevicePropertyDeviceIsRunningSomewhere.
     *
     * @param device Device.
     * @return True when any process does I/O on the device.
     */
    bool running_somewhere(AudioObjectID device) {
      AudioObjectPropertyAddress address {kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      UInt32 running = 0;
      UInt32 size = sizeof(running);
      return AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &running) == noErr && running != 0;
    }

    /**
     * @brief Read a device's nominal sample rate.
     *
     * @param device Device.
     * @return Rate in hertz, 0 when unknown.
     */
    double nominal_rate(AudioObjectID device) {
      AudioObjectPropertyAddress address {kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      Float64 rate = 0;
      UInt32 size = sizeof(rate);
      return AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &rate) == noErr ? rate : 0;
    }

    /**
     * @brief Check that every output stream of a device takes 32-bit float samples, which the IOProc writes.
     *
     * @param device Device.
     * @param error Receives the reason when it does not.
     * @return True when the IOProc can write to every output stream.
     */
    bool float_output(AudioObjectID device, std::string &error) {
      AudioObjectPropertyAddress address {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
      UInt32 size = 0;
      if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr || size == 0) {
        error = "the device has no output streams";
        return false;
      }
      std::vector<AudioObjectID> streams(size / sizeof(AudioObjectID));
      if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, streams.data()) != noErr) {
        error = "cannot list the device's output streams";
        return false;
      }
      for (auto stream : streams) {
        AudioObjectPropertyAddress format_address {kAudioStreamPropertyVirtualFormat, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioStreamBasicDescription format {};
        UInt32 format_size = sizeof(format);
        if (AudioObjectGetPropertyData(stream, &format_address, 0, nullptr, &format_size, &format) != noErr) {
          error = "cannot read the device's stream format";
          return false;
        }
        if (format.mFormatID != kAudioFormatLinearPCM || !(format.mFormatFlags & kAudioFormatFlagIsFloat) || format.mBitsPerChannel != 32) {
          error = "the device's output format is not 32-bit float";
          return false;
        }
      }
      return true;
    }

    /**
     * @brief Read the device's I/O buffer size.
     *
     * @param device Device.
     * @return Frames per I/O cycle, 0 when unknown.
     */
    UInt32 buffer_frames(AudioObjectID device) {
      AudioObjectPropertyAddress address {kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
      UInt32 frames = 0;
      UInt32 size = sizeof(frames);
      return AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &frames) == noErr ? frames : 0;
    }

    /**
     * @brief CoreAudio output for the microphone passthrough.
     */
    class coreaudio_output_t: public microphone::output_t {
    public:
      /**
       * @brief Create the output.
       *
       * @param device UID or name of the target; empty for the Sunshine Microphone feed.
       */
      explicit coreaudio_output_t(std::string device):
          spec {std::move(device)},
          queue {dispatch_queue_create("sunshine.microphone.devices", DISPATCH_QUEUE_SERIAL)} {
      }

      /**
       * @brief Stop playing, stop watching and release the listener queue.
       */
      ~coreaudio_output_t() override {
        stop();
        unwatch();
        dispatch_release(queue);
      }

      coreaudio_output_t(const coreaudio_output_t &) = delete;
      coreaudio_output_t &operator=(const coreaudio_output_t &) = delete;

      /**
       * @brief Name of the target device for logs.
       *
       * @return Configured device, or the feed device's name.
       */
      std::string describe() const override {
        return spec.empty() ? std::string {microphone::FEED_DEVICE_NAME} : spec;
      }

      /**
       * @brief Watch the device list and, for the feed, whether something records the visible microphone.
       *
       * @param changed Called on a private queue when something changed.
       */
      void watch(std::function<void()> changed) override {
        if (watching) {
          return;
        }
        callback = std::move(changed);
        listener = Block_copy(^(UInt32 count, const AudioObjectPropertyAddress *addresses) {
          for (UInt32 i = 0; i < count; ++i) {
            if (addresses[i].mSelector == kAudioHardwarePropertyServiceRestarted) {
              // The audio service lost every listener and IOProc of this process.
              service_restarted = true;
              restarted_since_start = true;
            }
          }
          relisten = true;
          callback();
        });
        add_system_listeners();
        watching = true;
        follow_microphone(true);
      }

      /**
       * @brief Remove every listener and wait for callbacks in progress.
       */
      void unwatch() override {
        if (!watching) {
          return;
        }
        remove_system_listeners();
        set_watched_microphone(kAudioObjectUnknown, false);
        dispatch_sync(queue, ^ {});
        Block_release(listener);
        listener = nullptr;
        callback = nullptr;
        watching = false;
      }

      /**
       * @brief Look up the target and the demand.
       *
       * @return Current status.
       */
      microphone::target_status_t status() override {
        microphone::target_status_t out;
        // After any change, listen again: device objects may have been re-created, and after an audio service
        // restart every listener has to be added again.
        const bool changed = relisten.exchange(false);
        if (watching && service_restarted.exchange(false)) {
          remove_system_listeners();
          add_system_listeners();
        }
        out.present = target() != kAudioObjectUnknown;
        if (spec.empty()) {
          auto mic = follow_microphone(changed);
          out.demand = mic != kAudioObjectUnknown && running_somewhere(mic);
        } else {
          out.demand = true;
        }
        return out;
      }

      /**
       * @brief Start an IOProc on the target device.
       *
       * @param buffer Samples to play.
       * @param error Receives the reason on failure.
       * @return True when the device runs.
       */
      bool start(microphone::jitter_buffer_t &buffer, std::string &error) override {
        stop();
        auto dev = target();
        if (dev == kAudioObjectUnknown) {
          error = "device not found";
          return false;
        }
        if (auto rate = nominal_rate(dev); std::fabs(rate - microphone::SAMPLE_RATE) > 0.5) {
          error = "the device runs at "s + std::to_string(static_cast<long>(rate)) + " Hz; set it to 48000 Hz in Audio MIDI Setup";
          return false;
        }
        if (!float_output(dev, error)) {
          return false;
        }
        // Converted in chunks of this size; an I/O cycle larger than that is filled in several reads.
        scratch.assign(std::max<std::size_t>(4096, buffer_frames(dev)), 0.0f);
        source = &buffer;
        restarted_since_start = false;
        running.store(true, std::memory_order_release);
        if (auto status = AudioDeviceCreateIOProcID(dev, &coreaudio_output_t::io_proc, this, &proc); status != noErr) {
          running.store(false, std::memory_order_release);
          proc = nullptr;
          error = "AudioDeviceCreateIOProcID failed: "s + ca::OSStatusToString(status);
          return false;
        }
        if (auto status = AudioDeviceStart(dev, proc); status != noErr) {
          running.store(false, std::memory_order_release);
          AudioDeviceDestroyIOProcID(dev, proc);
          proc = nullptr;
          error = "AudioDeviceStart failed: "s + ca::OSStatusToString(status);
          return false;
        }
        device = dev;
        BOOST_LOG(debug) << "microphone: output running on device "sv << device << ", "sv << channel_count(device, kAudioObjectPropertyScopeOutput) << " channels"sv;
        return true;
      }

      /**
       * @brief Stop and remove the IOProc.
       */
      void stop() override {
        if (!proc) {
          return;
        }
        running.store(false, std::memory_order_release);
        AudioDeviceStop(device, proc);
        AudioDeviceDestroyIOProcID(device, proc);
        proc = nullptr;
        device = kAudioObjectUnknown;
      }

      /**
       * @brief Check that the IOProc still runs on a live device that is the current target.
       *
       * @return False after an audio service restart, or when the device is gone, stopped or no longer the target.
       */
      bool running_on_target() override {
        if (!proc) {
          return false;
        }
        if (restarted_since_start || device != target()) {
          return false;
        }
        return uint_property(device, kAudioDevicePropertyDeviceIsAlive) && uint_property(device, kAudioDevicePropertyDeviceIsRunning);
      }

    private:
      /**
       * @brief Listen for device list changes and audio service restarts.
       */
      void add_system_listeners() {
        for (auto selector : {kAudioHardwarePropertyDevices, kAudioHardwarePropertyServiceRestarted}) {
          AudioObjectPropertyAddress address {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
          if (auto status = AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &address, queue, listener); status != noErr) {
            BOOST_LOG(warning) << "microphone: cannot watch the audio devices: "sv << ca::Status(status);
          }
        }
      }

      /**
       * @brief Remove the listeners added by add_system_listeners().
       */
      void remove_system_listeners() {
        for (auto selector : {kAudioHardwarePropertyDevices, kAudioHardwarePropertyServiceRestarted}) {
          AudioObjectPropertyAddress address {selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
          AudioObjectRemovePropertyListenerBlock(kAudioObjectSystemObject, &address, queue, listener);
        }
      }

      /**
       * @brief Resolve the target device.
       *
       * @return Device, or kAudioObjectUnknown.
       */
      AudioObjectID target() const {
        if (spec.empty()) {
          auto dev = device_by_uid(std::string {microphone::FEED_DEVICE_UID});
          return dev != kAudioObjectUnknown && channel_count(dev, kAudioObjectPropertyScopeOutput) > 0 ? dev : kAudioObjectUnknown;
        }
        return find_device(spec, kAudioObjectPropertyScopeOutput);
      }

      /**
       * @brief Look up the visible microphone and keep the running listener on it while watching.
       *
       * @param force Register the listener again even when the device ID did not change (IDs can be reused).
       * @return The visible microphone, or kAudioObjectUnknown.
       */
      AudioObjectID follow_microphone(bool force) {
        if (!spec.empty()) {
          return kAudioObjectUnknown;
        }
        auto mic = device_by_uid(std::string {microphone::MIC_DEVICE_UID});
        if (watching) {
          set_watched_microphone(mic, force);
        }
        return mic;
      }

      /**
       * @brief Move the running listener to another device.
       *
       * @param mic Device to watch, or kAudioObjectUnknown for none.
       * @param force Register again even when mic is the device already watched.
       */
      void set_watched_microphone(AudioObjectID mic, bool force) {
        if (mic == watched_mic && !force) {
          return;
        }
        AudioObjectPropertyAddress address {kAudioDevicePropertyDeviceIsRunningSomewhere, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        if (watched_mic != kAudioObjectUnknown) {
          // Fails harmlessly when the device is already gone.
          AudioObjectRemovePropertyListenerBlock(watched_mic, &address, queue, listener);
        }
        watched_mic = kAudioObjectUnknown;
        if (mic != kAudioObjectUnknown) {
          if (auto status = AudioObjectAddPropertyListenerBlock(mic, &address, queue, listener); status == noErr) {
            watched_mic = mic;
          } else {
            BOOST_LOG(warning) << "microphone: cannot watch \""sv << microphone::MIC_DEVICE_NAME << "\": "sv << ca::Status(status);
          }
        }
      }

      /**
       * @brief IOProc: fill the output with the microphone on the first two channels and silence elsewhere.
       *
       * @param output Device output buffers.
       */
      void render(AudioBufferList *output) {
        if (!output || output->mNumberBuffers == 0) {
          return;
        }
        const bool on = running.load(std::memory_order_acquire);
        const auto &first = output->mBuffers[0];
        const auto frames = first.mDataByteSize / (std::max<UInt32>(first.mNumberChannels, 1) * sizeof(float));
        std::size_t done = 0;
        while (done < frames) {
          const auto chunk = std::min<std::size_t>(frames - done, scratch.size());
          if (on) {
            source->read(scratch.data(), chunk);
          } else {
            std::fill_n(scratch.data(), chunk, 0.0f);
          }
          unsigned channel_base = 0;
          for (UInt32 b = 0; b < output->mNumberBuffers; ++b) {
            auto &buf = output->mBuffers[b];
            const auto channels = std::max<UInt32>(buf.mNumberChannels, 1);
            auto *data = static_cast<float *>(buf.mData);
            const auto buffer_frames = buf.mDataByteSize / (channels * sizeof(float));
            if (data) {
              const auto end = std::min<std::size_t>(done + chunk, buffer_frames);
              for (auto i = done; i < end; ++i) {
                for (UInt32 c = 0; c < channels; ++c) {
                  data[i * channels + c] = channel_base + c < 2 ? scratch[i - done] : 0.0f;
                }
              }
            }
            channel_base += channels;
          }
          done += chunk;
        }
      }

      /**
       * @brief CoreAudio entry point of the IOProc.
       *
       * @param output Device output buffers.
       * @param context The output object.
       * @return noErr.
       */
      static OSStatus io_proc(AudioObjectID, const AudioTimeStamp *, const AudioBufferList *, const AudioTimeStamp *, AudioBufferList *output, const AudioTimeStamp *, void *context) {
        static_cast<coreaudio_output_t *>(context)->render(output);
        return noErr;
      }

      std::string spec;  ///< Configured target; empty for the feed device.
      dispatch_queue_t queue;  ///< Serial queue for property listeners.
      std::function<void()> callback;  ///< Change notification.
      AudioObjectPropertyListenerBlock listener = nullptr;  ///< Listener block shared by all registrations.
      bool watching = false;  ///< Listeners are registered.
      AudioObjectID watched_mic = kAudioObjectUnknown;  ///< Visible microphone with a running listener.
      AudioObjectID device = kAudioObjectUnknown;  ///< Device the IOProc runs on.
      AudioDeviceIOProcID proc = nullptr;  ///< Running IOProc.
      microphone::jitter_buffer_t *source = nullptr;  ///< Samples to play.
      std::vector<float> scratch;  ///< Mono samples of one chunk, allocated before the IOProc starts.
      std::atomic<bool> running {false};  ///< The IOProc may read the source.
      std::atomic<bool> relisten {false};  ///< A change was reported; register the device listeners again.
      std::atomic<bool> service_restarted {false};  ///< The audio service restarted; register the system listeners again.
      std::atomic<bool> restarted_since_start {false};  ///< The audio service restarted after the IOProc was started.
    };
  }  // namespace

  unsigned channel_count(AudioObjectID device, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress address {kAudioDevicePropertyStreamConfiguration, scope, kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(device, &address, 0, nullptr, &size) != noErr || size < sizeof(AudioBufferList)) {
      return 0;
    }
    std::vector<std::uint8_t> storage(size);
    auto *list = reinterpret_cast<AudioBufferList *>(storage.data());
    if (AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, list) != noErr) {
      return 0;
    }
    unsigned channels = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
      channels += list->mBuffers[i].mNumberChannels;
    }
    return channels;
  }

  AudioObjectID find_device(const std::string &spec, AudioObjectPropertyScope scope) {
    if (spec.empty()) {
      return kAudioObjectUnknown;
    }
    if (auto dev = device_by_uid(spec); dev != kAudioObjectUnknown && channel_count(dev, scope) > 0) {
      return dev;
    }
    for (auto dev : all_devices()) {
      if (string_property(dev, kAudioObjectPropertyName) == spec && channel_count(dev, scope) > 0) {
        return dev;
      }
    }
    return kAudioObjectUnknown;
  }

  bool carries_microphone_passthrough(const std::string &uid, const std::string &name) {
    if (uid == microphone::MIC_DEVICE_UID) {
      return true;
    }
    const auto &target = config::input.mic_device;
    return config::input.mic_passthrough && !target.empty() && (uid == target || name == target);
  }
}  // namespace platf::mic_output

namespace platf {
  std::unique_ptr<microphone::output_t> make_microphone_output(const std::string &device) {
    return std::make_unique<mic_output::coreaudio_output_t>(device);
  }
}  // namespace platf
