# Sunshine Microphone (macOS virtual microphone)

A CoreAudio AudioServerPlugIn (`SunshineMicrophone.driver`) that lets the microphone of
the streaming client (the PC running Moonlight) show up on the macOS host as an ordinary
input device, **Sunshine Microphone**, usable by any app (Zoom, Telegram, Voice Memos, ...).

## How it works

The driver publishes two devices that share one clock and one ~1 s ring buffer:

| Device | UID | Direction | Visible |
|---|---|---|---|
| Sunshine Microphone | `SunshineMicrophone_UID` | input, 1 ch | yes, can be the default input |
| Sunshine Microphone Feed | `SunshineMicrophoneFeed_UID` | output, 1 ch | hidden, never a default device |

Format on both: 32-bit float, mono, 48000 Hz only.

Audio written to the hidden feed at sample time T is read by the microphone at sample
time T (loopback through the shared ring, as BlackHole does within one device). Each ring
slot remembers which sample time it was written for, so the microphone never plays stale
or repeated audio: regions the feed has not written, audio written a ring lap ago, and
anything left over after the feed stops all read as silence. While nobody records from the
microphone, writes to the feed are dropped.

`kAudioDevicePropertyDeviceIsRunningSomewhere` is tracked per device: it is 1 on the
microphone only while some app is recording from it. Sunshine's own IO on the feed does not
affect it.

Latency: 1 ms device latency + 2 ms safety offset per side, plus the IO buffer sizes of the
writer and the reader.

## How Sunshine uses it

1. The PC companion captures the real microphone (s16le mono 48 kHz) and sends it to the host
   over the paired TLS channel.
2. Sunshine finds the feed with `kAudioHardwarePropertyTranslateUIDToDevice`
   (`SunshineMicrophoneFeed_UID`; it is hidden, so it is not in the device list), converts
   the samples to float32 and plays them into it.
3. Sunshine listens to `kAudioDevicePropertyDeviceIsRunningSomewhere` on
   `SunshineMicrophone_UID` and tells the PC to open its microphone when an app starts
   recording and to close it when the last one stops.

## Build

```sh
./build.sh                                  # ad hoc signature
SIGN_IDENTITY="<name or SHA-1>" ./build.sh  # sign with a specific identity
```

Produces a universal (arm64 + x86_64) `out/SunshineMicrophone.driver`, signed with
`SIGN_IDENTITY` (default `-`, ad hoc). The identity is always passed to `codesign`
explicitly. `ARCHS="arm64"` builds a single architecture.

Requires the Xcode command line tools (clang, SDK); no Xcode project.

## Test

```sh
./test/run.sh
```

Loads the built driver in-process with a fake HAL host (no root, nothing installed) and
checks devices, UIDs, hidden flags, stream directions and formats, the shared clock,
loopback at matching sample times, silence for unwritten / stale / post-stop regions,
dropped writes while the microphone is idle, per-device running state and its change
notifications, and a 1.5 s two-thread real-time run of writer and reader.

## Install / uninstall

```sh
sudo ./install.sh     # copies to /Library/Audio/Plug-Ins/HAL, restarts coreaudiod, waits for the device
sudo ./uninstall.sh   # removes it, restarts coreaudiod
```

Both are idempotent. Restarting coreaudiod briefly interrupts all audio on the Mac.

## Notes

- macOS asks each app for microphone permission the first time it records, as with any
  microphone.
- Use headphones on the PC, or acoustic echo cancellation in the calling app, otherwise the
  far end hears itself: host audio streamed to the PC speakers gets picked up by the PC
  microphone and sent back.
- Only 48 kHz is offered; apps that want another rate get CoreAudio's usual conversion.
