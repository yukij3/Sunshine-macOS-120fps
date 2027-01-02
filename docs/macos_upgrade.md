# macOS upgrade

This fork of Sunshine makes a Mac a better streaming host: 1440p at 120 fps on Apple silicon, lower and steadier
latency, correct colors, and a shared clipboard with Moonlight on Windows. Everything else is upstream Sunshine.

## What changed

| Change | Effect |
|--------|--------|
| [`vt_frames_in_flight`](configuration.md#vt_frames_in_flight) (1-3) | VideoToolbox may encode the next frame while the previous one is still in the encoder, and each packet is sent as soon as its frame is done. With 2, an M2 Pro streams 2560x1440 HEVC at 120 fps; with 1 it tops out around 87 fps. |
| [`vt_low_latency_rc`](configuration.md#vt_low_latency_rc), now opt-in | VideoToolbox's low-latency rate control roughly halves the Apple silicon encoder's throughput at high resolutions. Standard rate control (still realtime, no frame reordering) is now the default. |
| Color range and matrix from the client | Capture in the range (full or limited) and matrix (Rec. 601 or 709) the client asked for, rendered to sRGB. Moonlight 6.2 asks for full range; before, it got limited range and washed-out blacks. |
| Latency-critical activity while streaming | A host with no visible window (a LaunchAgent, a headless Mac) is no longer put under App Nap or timer coalescing during a stream. |
| VideoToolbox property log, `MaxFrameDelayCount = 0` | A debug log shows exactly how each encoder session was configured. |
| Privacy indicator kept out of the capture | Cherry-picked from upstream: the purple screen-recording dot does not appear in the stream. |
| [Clipboard sharing](clipboard.md) | Copy and paste between the Mac and the Moonlight PC: text, images, HTML and RTF, both ways, secured by the existing Moonlight pairing. |
| [Microphone passthrough](microphone.md) | Apps on the Mac record the PC's microphone from a "Sunshine Microphone" input, over the same pairing. The PC's microphone is open only while something records it. |
| [Trackpad gestures](trackpad.md) | A client that supports the trackpad channel scrolls with phases and momentum, pinches, rotates, smart-zooms, and swipes between Spaces and into Mission Control. Verified on macOS 27. |
| Scroll remainder | High-resolution wheel steps smaller than a pixel add up instead of being dropped. A full wheel detent is the same event as before. |
| [Virtual display](virtual_display.md) | An optional virtual display takes the resolution and frame rate of each client that connects. |
| [`prep-cmd-on-resume`](app_examples.md#prep-commands-on-resume) | An application's prep commands can run again when a client resumes it, so they can adapt the host to a second device. |
| `scripts/build-install.sh` | Builds, signs with an identity you name, and installs `Sunshine.app`. |

### Measured

Mac mini M2 Pro (headless, 2560x1440 virtual display), Moonlight-qt 6.2 on a Windows PC over gigabit Ethernet,
HEVC 8-bit at 100 Mbps, 120 fps requested, frame-rate test page in a browser:

| Settings | Stream frame rate | Host processing latency (avg) |
|----------|-------------------|-------------------------------|
| `vt_frames_in_flight = 2`, standard rate control | 120.1 fps | 11.8 ms |
| `vt_frames_in_flight = 1`, standard rate control | about 87 fps (encoder test) | 14.0 ms (at 60 fps content) |
| `vt_frames_in_flight = 1`, low-latency rate control (upstream behavior) | 79.7 fps | 16.8 ms |

## Install

Requirements: macOS 15 or newer on Apple silicon, the build dependencies from [Building](building.md#macos)
(Homebrew: `boost cmake miniupnpc ninja node openssl@3 opus pkg-config qtbase qtsvg`).

1. Pick a code-signing identity and keep using it. macOS ties Screen Recording, Accessibility and the other
   permissions to the signature, so a build signed with the same identity keeps them, and a different one has to be
   granted again. A self-signed "Code Signing" certificate made in Keychain Access (Certificate Assistant > Create a
   Certificate) works. List identities with `security find-identity -p codesigning`.
2. Build and install to `/Applications`:

   ```sh
   git clone --recurse-submodules <this repository> sunshine && cd sunshine
   scripts/build-install.sh -s <SHA-1 of your identity>     # or -s - for an ad hoc signature
   ```

   The script never picks an identity on its own. `-l <LaunchAgent label>` restarts your LaunchAgent after
   installing; `--help` lists the other options.
3. Start Sunshine (open the app, or run it from a LaunchAgent), open the Web UI at `https://localhost:47990`, create
   the login, and grant the permissions macOS asks for (see [Getting started](getting_started.md#macos)).
4. Set the encoder options, either in the Web UI (**Configuration > VideoToolbox Encoder**) or in `sunshine.conf`:

   ```
   encoder = videotoolbox
   vt_frames_in_flight = 2
   ```

   `vt_low_latency_rc` already defaults to `disabled`.
5. Pair Moonlight as usual and set it to your display's resolution and refresh rate.
6. For the shared clipboard, run `SunshineClipboard.exe` once on the Windows PC (see [Clipboard sharing](clipboard.md)).
   It installs itself and uses Moonlight's pairing; there is nothing to configure.
7. For the microphone, install the Sunshine Microphone driver on the Mac (`tools/virtual-mic`, see
   [Microphone passthrough](microphone.md)) and pick "Sunshine Microphone" as the input in the app on the Mac.
8. To have the display follow the client's resolution, install the virtual display (`tools/virtual-display`, see
   [Virtual display](virtual_display.md)).

### Headless Macs and virtual displays: avoid HiDPI

On a Mac without a monitor, stream a virtual display set to the client's resolution and refresh rate, for example
2560x1440 at 120 Hz. [VDisplay](virtual_display.md) can do this for each client.

Use a **1x (non-HiDPI)** mode. With a HiDPI ("Retina") virtual display, ScreenCaptureKit
delivers at most 60 frames per second, whatever the display's refresh rate, so the stream cannot go above 60 fps.
Check the mode in **System Settings > Displays**: the resolution list should show the plain 2560x1440 entry, not one
marked as scaled or HiDPI.

## Building the clipboard companion

The Windows companion is in `tools/clipboard-companion`. It builds on macOS, Linux or Windows with the .NET 8 SDK or
newer:

```sh
tools/clipboard-companion/build.sh                    # out/SunshineClipboard.exe, needs the .NET 8 Desktop Runtime
tools/clipboard-companion/build.sh --self-contained   # no runtime needed, much larger
```
