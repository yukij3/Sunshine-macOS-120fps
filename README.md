<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-logo-dark.svg">
    <img src="docs/images/farshine-logo.svg" alt="Farshine" width="420">
  </picture>
</p>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-header-dark.webp">
    <img src="docs/images/farshine-header.webp" width="720"
         alt="The remote Mac, a block ruled like a plot, and your screen, a light card, joined across a field of printed dots by one orange beam.">
  </picture>
</p>

# Farshine Host

Work on a remote Mac as if it were local. Farshine Host runs on that Mac, and the
[Farshine](https://github.com/yukij3/farshine-client) client runs on the computer in front of you, a Mac or a Windows
PC.

- From a Mac, your trackpad gestures work on the remote Mac: momentum scrolling, pinch, page swipes, and three-finger
  Spaces and Mission Control after a [short setup](#gesture-setup).
- Copy on one computer and paste on the other: text, images, HTML and RTF.
- With the optional [virtual display](#virtual-display), the picture is sharp at the resolution you set in the client,
  even from a Mac with no monitor.
- Delay is low: 11.8 ms average processing time on the host at 1440p and 120 fps, on an M2 Pro Mac mini over gigabit
  Ethernet with [one setting changed](#first-start-and-permissions) ([measurements](docs/macos_upgrade.md#measured)).
- You pair once. Everything added here uses that pairing, so there is no new port to open and no second sign-in.

Plain [Sunshine](https://github.com/SunshineStream/Sunshine) and [Moonlight](https://moonlight-stream.org), which these
two are forked from, send a trackpad as scroll wheel steps and have no shared clipboard.

Official Moonlight can connect to this host, and Farshine to an ordinary Sunshine, without the additions that need both
sides.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-screen-connect-dark.webp">
    <img src="docs/images/farshine-screen-connect-light.webp" width="720"
         alt="The Farshine window on your Mac while it connects to a remote computer.">
  </picture>
  <br>
  <em>Farshine connecting to a remote computer.</em>
</p>

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-screen-apps-dark.webp">
    <img src="docs/images/farshine-screen-apps-light.webp" width="720"
         alt="The Farshine window on your Mac showing the apps of a remote computer.">
  </picture>
  <br>
  <em>The apps of the remote computer, as Farshine lists them.</em>
</p>

## Platforms

Farshine targets macOS and Windows. The Windows host comes as test builds only. No other operating system is supported.

| Part   | Platform | Status                 | How to get it |
|--------|----------|------------------------|---------------|
| Host   | macOS    | Available              | [Release](#host) without gestures, or [source](#building) |
| Host   | Windows  | Test builds, no release | [CI artifact](#host-on-windows), or [source](#building) |
| Client | macOS    | Available              | [Homebrew or a zip file](#client-on-macos) |
| Client | Windows  | Available              | [Installer, Scoop or a portable zip](#client-on-windows) |

## How the parts fit together

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-parts-dark.svg">
    <img src="docs/images/farshine-parts.svg" width="600"
         alt="Farshine Host (Sunshine.app) on the remote Mac is connected to Farshine on your Mac. Screen, sound, keyboard and mouse use the Moonlight stream. Clipboard and gestures use the HTTPS port, 47984. On Windows, Farshine has clipboard and microphone built in, without gestures.">
  </picture>
</p>

Streaming uses the ordinary Moonlight protocol. Clipboard, microphone and gestures each open their own connection to the
HTTPS port that Sunshine already listens on (47984 by default). The host accepts them only with the certificate created
at pairing, and only while that client is streaming. The protocols are documented for [clipboard](docs/clipboard.md),
[microphone](docs/microphone.md) and [trackpad gestures](docs/trackpad.md).

## Features by client

| Feature | Farshine on macOS | Farshine on Windows |
|---------|-------------------|---------------------|
| Video, sound, keyboard and mouse | Yes | Yes |
| Mac desktop follows the client's resolution ([optional](#virtual-display)) | Yes | Yes |
| Clipboard in both directions: text, images, HTML, RTF | Yes, built in | Yes, built in |
| Client's microphone on the remote computer | No | Yes, built in |
| Two-finger scrolling with momentum | Yes | Ordinary wheel scrolling |
| Pinch to zoom | Yes | No |
| Two-finger swipe back and forward | Yes | No |
| Three-finger Spaces and Mission Control | Yes, after a [trackpad setting](#gesture-setup) | No |
| Rotate, smart zoom, other multi-finger swipes | Implemented, not yet confirmed in live use | No |

Official Moonlight on Windows can add the clipboard and the microphone with the [companion](#client-on-windows).
Official Moonlight on other systems may connect with the standard features, but it is not supported.

The host also changes a few things for every client:

- VideoToolbox can encode two frames at once, which allows 2560x1440 at 120 fps on Apple silicon
  ([a setting](#first-start-and-permissions)).
- The screen is captured in the color range and matrix the client asks for. A client that asks for full range no longer
  gets washed-out blacks.
- A headless or background host is kept out of App Nap while streaming.
- Ctrl, Option, Shift and Command pressed or held on their own reach macOS.
- Small high-resolution scroll steps add up instead of being dropped.

The frame rate was measured on a headless Mac mini M2 Pro with a 2560x1440 virtual display, streaming HEVC 8-bit at
100 Mbps over gigabit Ethernet to Moonlight-qt 6.2 on a Windows PC, with 120 fps requested and a frame rate test page on
screen. With two frames in flight the stream reached 120.1 fps at 11.8 ms average host processing latency. With
upstream Sunshine's encoder settings it reached 79.7 fps at 16.8 ms. Details are in
[the measurements](docs/macos_upgrade.md#measured).

## Requirements

On the remote Mac:

- Apple silicon and macOS 15 or newer.
- The app in release 2026.12.27 was built and tested on macOS 27 and may not run on older versions. Build from source
  there.
- Trackpad gestures have been verified on macOS 27 only.

On the computer in front of you, one of these:

- A Mac with Apple silicon and macOS 13 or newer.
- A PC with Windows 10 or newer on an x64 processor.

## Install

### Host

These steps are for a Mac. For a PC, see [Host on Windows](#host-on-windows).

Release [2026.12.27](https://github.com/yukij3/farshine/releases/tag/macos-upgrade-2026.12.27), a pre-release and the
latest as of January 2027, does not include trackpad gestures. If you want them,
[build from source](#building). To install the release:

1. Download `Sunshine-macos-arm64.zip` and unzip it.
2. Quit Sunshine if it is running, and move `Sunshine.app` to `/Applications`.
3. The app is signed with a self-signed certificate and is not notarized, so remove the quarantine mark:

   ```sh
   xattr -dr com.apple.quarantine /Applications/Sunshine.app
   ```

4. Open `Sunshine.app`.

The app keeps Sunshine's name (`Sunshine.app`, and the web UI says Sunshine) and bundle identifier
(`dev.lizardbyte.app.Sunshine`), so macOS permissions and pairings carry over. Permissions are also tied to the code
signature, so if it changes, for instance when you switch from an official Sunshine build, grant them again.

The same release has `Sunshine-macos-tools.zip`, with the two optional parts below already built. Remove the quarantine
mark from the unzipped folder too. If you build from source, run each part's `build.sh` before its `install.sh`.

### Virtual display

Without a virtual display, the host streams the Mac's display at that display's own size. The VDisplay tool adds one
that takes the resolution and frame rate of each client that connects. It relies on `CGVirtualDisplay`, a private Apple
API.

Run `tools/virtual-display/install.sh` as the user who runs Sunshine, without `sudo`. Then add its prep command to the
Desktop application as described in [Virtual display](docs/virtual_display.md#setup).

### Microphone

To let apps on the Mac record the client's microphone, run `sudo tools/virtual-mic/install.sh`, which restarts the Mac's
audio service. Then choose **Sunshine Microphone** as the input in the app that should hear you. Farshine on Windows and
the Windows companion send a microphone; Farshine on a Mac does not yet. See
[Microphone passthrough](docs/microphone.md).

### Host on Windows

There is no release of the Windows host, only test builds. Open the latest successful run of the
[Farshine Windows](https://github.com/yukij3/farshine/actions/workflows/farshine-windows.yml) workflow on `master` and
download the artifact `build-Windows-AMD64` (`build-Windows-ARM64` for ARM64). Downloading needs a GitHub login, and
artifacts expire. It contains `Sunshine-Windows-AMD64-installer.msi`, `Sunshine-Windows-AMD64-lite.zip` and debugging
symbols, all unsigned. The ARM64 files have `ARM64` in their names.

> [!WARNING]
> The installer replaces an installed official Sunshine, which has the same identity, folder and service, and keeps its
> configuration.

It installs no drivers. [Windows host](docs/windows_host.md) says what works there and how to remove it. On a real PC,
streaming and sharing text and images through the clipboard in both directions have been tried with the zip. The
installer is tested in CI only. Gestures on Windows and a microphone played into a virtual audio cable have not been
tried by hand.

### Client on macOS

Farshine runs on Apple silicon with macOS 13 or newer. Install it with [Homebrew](https://brew.sh):

```sh
brew install --cask yukij3/tap/farshine
```

Or download `Farshine-<version>-macos-arm64.zip` from the
[latest release](https://github.com/yukij3/farshine-client/releases/latest), move Farshine to Applications and open it.
macOS blocks it once, because it is not notarized: choose **Open Anyway** in **System Settings > Privacy & Security**.
The [client README](https://github.com/yukij3/farshine-client#macos) says more.

### Client on Windows

Run `FarshineSetup-<version>.exe` from the
[latest release](https://github.com/yukij3/farshine-client/releases/latest). It is not signed, so if SmartScreen warns,
choose **More info > Run anyway**. Or install with [Scoop](https://scoop.sh):

```sh
scoop bucket add farshine https://github.com/yukij3/scoop-farshine
scoop install farshine/farshine
```

There is also a portable zip. Clipboard sharing and the microphone are built in, and trackpad gestures are not
available. The [client README](https://github.com/yukij3/farshine-client#windows) says more.

Official Moonlight still works, with the companion for clipboard and microphone:

1. Install official [Moonlight](https://moonlight-stream.org) and [pair it](#pairing) with the host.
2. Download `SunshineClipboard.exe` (or `SunshineClipboard-selfcontained.exe`) from the
   [release](https://github.com/yukij3/farshine/releases/tag/macos-upgrade-2026.12.27) and run it once. The first needs
   the [.NET 8 Desktop Runtime](https://dotnet.microsoft.com/download/dotnet/8.0).

The companion installs itself for the current user, starts at logon and works while a Moonlight stream is open. It
reuses Moonlight's pairing, so there is nothing to configure. `SunshineClipboard.exe --uninstall` removes it.

## First start and permissions

On the remote Mac, open `https://localhost:47990`, accept the browser's warning about the self-signed certificate and
create a user name and password. Then grant what macOS asks for:

| Permission | Needed for |
|------------|------------|
| Screen Recording | Capturing the screen |
| Keyboard and mouse control (Accessibility) | Input, including gestures |
| Local Network | Letting clients find the Mac |
| System Audio Recording | Streaming the Mac's sound |
| Paste from Other Apps, set to Allow, if macOS asks | Clipboard sharing |

**Troubleshooting > Permissions** in the web UI lists the permissions and opens the matching pages of System Settings.
Passing the microphone through needs no permission for Sunshine itself, but each app on the Mac that records from
Sunshine Microphone asks for its own.

For 2560x1440 at 120 fps, set **Configuration > VideoToolbox Encoder > VideoToolbox Frames in Flight** to 2, or add
this to `sunshine.conf`:

```ini
encoder = videotoolbox
vt_frames_in_flight = 2
```

On a Mac without a monitor, use a virtual display in a 1x (non-HiDPI) mode. A HiDPI virtual display limits capture to
60 fps. VDisplay always sets a 1x mode.

## Pairing

1. Open Farshine or Moonlight and select the Mac. If it is not listed, add it by address.
2. The client shows a PIN. In the host's web UI, open **PIN**, type it and give the device a name.
3. Back in the client, open **Desktop**.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-pairing-dark.webp">
    <img src="docs/images/farshine-pairing.webp" width="480"
         alt="A four-digit code on your side and four empty places for it on the remote Mac, linked by a dry brush sweep.">
  </picture>
  <br>
  <em>The code the client shows is typed into the host's web UI.</em>
</p>

Farshine on a Mac, and the version installed on Windows by its installer, share settings and pairings with official
Moonlight, so a computer that is already paired needs nothing more. Don't stream from the same host with both at once,
because the host sees them as one client. The Scoop and portable versions keep their own settings and are paired
separately.

The client sends the Command key (the Windows key on a PC) to the remote computer only if you let system shortcuts go
there: in Farshine under **Settings > Keyboard and mouse > System keyboard shortcuts**, in official Moonlight with
**Capture system keyboard shortcuts**. Do that for desktop work.

## Gesture setup

Gestures need Farshine on a Mac. By default macOS uses three and four fingers for Spaces and Mission Control, and
Farshine cannot stop it from acting on them, so it forwards only the swipes that macOS leaves free.

On the Mac in front of you, move the system gestures to four fingers in **System Settings > Trackpad > More Gestures**:

| Setting | Value |
|---------|-------|
| Swipe between full-screen applications | Swipe Left or Right with Four Fingers |
| Mission Control | Swipe Up with Four Fingers |
| App Exposé | Swipe Down with Four Fingers, or Off |

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/farshine-gestures-dark.svg">
    <img src="docs/images/farshine-gestures.svg" width="600"
         alt="After this change, three-finger swipes on the Mac in front of you switch Spaces and open Mission Control on the remote Mac. Four-finger swipes stay on the Mac in front of you.">
  </picture>
</p>

Turn off **Three finger drag** in the accessibility settings if you use it, since it takes three fingers away again.

Farshine never changes these settings. It reads them when a stream starts and when its window becomes active.
Two-finger scrolling and pinching need no setup. Gestures are on by default on both sides: **Send trackpad gestures to
the host** in Farshine under **Settings > Keyboard and mouse**, and **Trackpad Gestures** in the host's web UI.

## Settings for weak networks

This fork has no measurements on slow or lossy links yet. These are the controls to try.

In the client's settings:

- Lower **Video bitrate**.
- Lower the resolution or the frame rate. With the virtual display, the Mac's desktop changes to the resolution you
  choose.
- Turn on **Show performance stats while streaming** to see whether the network is dropping frames. The shortcut is
  Control+Option+Shift+S on a Mac and Ctrl+Alt+Shift+S on Windows.

On the host, in the web UI or `sunshine.conf`:

- [`max_bitrate`](docs/configuration.md#max_bitrate) caps the bitrate whatever the client asks for. The default, 0,
  sets no cap.
- [`fec_percentage`](docs/configuration.md#fec_percentage) (default 20) is the amount of error correction data. A higher
  value recovers from more packet loss and uses more bandwidth.

## Troubleshooting

| Problem | What to check |
|---------|---------------|
| macOS refuses to open the downloaded app | Remove the quarantine mark ([step 3](#host)). |
| Permissions are missing after an update | The new build has a different signature. Grant them again. If a switch is on and access is still denied, remove the Sunshine entry and add the installed app again. |
| No more than 60 fps on a Mac without a monitor | The virtual display is in a HiDPI mode. Switch to 1x. |
| 1440p does not reach 120 fps | Set `vt_frames_in_flight = 2`. |
| No gestures at all | The host must be built from source (release 2026.12.27 has none), with gestures and mouse input enabled there and gesture sending on in Farshine. Farshine's log, `/tmp/Moonlight-*.log`, should say `Trackpad channel is open`. |
| Three-finger swipes move the local Mac | See [Gesture setup](#gesture-setup). |
| Command shortcuts act on the local computer | Let **System keyboard shortcuts** go to the remote computer ([pairing](#pairing)). |
| The clipboard does not sync | Check that sharing is on at both ends and that macOS allows Paste from Other Apps. The host log (**Troubleshooting** in the web UI) has lines that start with `clipboard:`. |
| The clipboard does not sync with Farshine on Windows | Check **Share the clipboard with the host** in Farshine and read its log, `%TEMP%\Moonlight-*.log`. |
| The clipboard does not sync with official Moonlight on Windows | Stream with it and read `%LOCALAPPDATA%\SunshineClipboard\clipboard.log`. |
| The Mac does not hear the microphone | See [microphone troubleshooting](docs/microphone.md#troubleshooting). |
| A second device gets the first one's resolution | A dropped client counts as streaming for 10 seconds by default. Wait, then reconnect. See [virtual display troubleshooting](docs/virtual_display.md#troubleshooting). |

## Known limitations

- No published release includes trackpad gestures yet.
- The client is built for Apple silicon Macs and x64 Windows PCs only, and its packages are not signed by Apple or
  Microsoft.
- The Windows host comes as test builds only.
- Trackpad gestures need a Mac client.
- A Mac client cannot send its microphone yet.
- The clipboard does not carry files, and one copy is limited to 32 MB. Changes made on the host while no client is
  connected are not sent.
- Gestures use undocumented macOS event fields and the virtual display uses a private API. A macOS update can break
  either.
- Releases are not notarized.
- The web UI's update check still looks at upstream Sunshine. Installing the build it offers replaces Farshine Host with
  official Sunshine.

## Building

Build the host on an Apple silicon Mac with the Xcode command line tools and Homebrew:

```sh
brew install boost cmake miniupnpc ninja node openssl@3 opus pkg-config qtbase qtsvg
git clone --recurse-submodules https://github.com/yukij3/farshine.git
cd farshine
security find-identity -p codesigning     # lists your signing identities
scripts/build-install.sh -s <SHA-1 of your identity>
```

The script builds `Sunshine.app`, signs it with the identity you name and installs it to `/Applications`. Quit a running
Sunshine first. A self-signed code signing certificate made in Keychain Access is enough, and using the same one for
every build keeps your permissions. `-s -` signs ad hoc instead, and then macOS asks for the permissions again after
every build. `--help` lists the other options.

The optional parts and the Windows companion have their own build scripts:

```sh
tools/virtual-display/build.sh
tools/virtual-mic/build.sh
tools/clipboard-companion/build.sh        # needs the .NET 8 SDK or newer
```

On a PC, the host is built with MSYS2, see [Building on Windows](docs/building.md#windows).

To build the client, see [Farshine](https://github.com/yukij3/farshine-client#build-from-source).

## Contributing

Open issues and pull requests in this repository, with pull requests against the `master` branch. Problems with
anything Farshine adds belong here, not with the Sunshine or Moonlight projects.

The rules for pull requests are in [CONTRIBUTING.md](CONTRIBUTING.md).

The host tests are in `tests/` and build into `test_sunshine` when the CMake option `BUILD_TESTS` is on. VDisplay and
the microphone driver each have a `test/run.sh` under `tools/`.

## Credits and licence

Farshine Host is built on [Sunshine](https://github.com/SunshineStream/Sunshine), started by loki and developed by
LizardByte and the Sunshine contributors. Farshine is built on
[Moonlight](https://github.com/moonlight-stream/moonlight-qt) by Cameron Gutman and the Moonlight Game Streaming
Project. Farshine Host and Farshine are independent forks. Neither upstream project endorses them or is responsible for
them.

macOS has no public API for creating gesture events. The facts needed to do it came from WebKit, Apple's IOHIDFamily,
[Mac Mouse Fix](https://github.com/noah-nuebling/mac-mouse-fix) by Noah Nuebling and
[InstantSpaceSwitcher](https://github.com/jurplel/InstantSpaceSwitcher) by jurplel. No code was taken from them.

Farshine Host is licensed under the [GNU General Public License v3.0](LICENSE). See also [NOTICE](NOTICE).
