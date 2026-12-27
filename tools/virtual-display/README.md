# VDisplay (macOS virtual display)

A small app that keeps one virtual display on the Mac and changes its resolution and refresh rate on request, plus
`vdisplay-for-client.sh`, a Sunshine prep command that sets it to the resolution of the connecting client.

For the Sunshine setup, see [Virtual display](../../docs/virtual_display.md).

The display is created with `CGVirtualDisplay`, a private Apple API. Apple does not document or support it, and a
macOS update may change or remove it.

## Build

```sh
./build.sh                                  # ad hoc signature
SIGN_IDENTITY="<name or SHA-1>" ./build.sh  # sign with a specific identity
```

Produces a universal (arm64 + x86_64) `out/VDisplay.app`, signed with `SIGN_IDENTITY` (default `-`, ad hoc). The
identity is always passed to `codesign` explicitly. `ARCHS="arm64"` builds a single architecture.

Requires the Xcode command line tools (clang, SDK); no Xcode project. The app needs macOS 14 or newer.

## Install / uninstall

```sh
./install.sh     # copies to ~/Applications, starts it now and at every login (LaunchAgent), no root needed
./uninstall.sh   # turns the display off, removes the app and the LaunchAgent
```

Both can be run again. Installing over a running VDisplay removes its display for a moment, so do not do it while
streaming that display. The app logs to `~/Library/Logs/vdisplay.log`.

## Use

Click the Dock icon for the settings window (aspect ratio, resolution, refresh rate, Retina). Quitting the app turns
the display off. The first start uses 1920x1080 at 60 Hz; later starts use the last settings.

The same binary, `~/Applications/VDisplay.app/Contents/MacOS/VDisplay`, controls the running app:

```sh
VDisplay --set --size 2560x1440 --hz 120 --retina off   # change the display; starts the app if needed
VDisplay --start | --open | --quit                      # turn on, show the settings window, turn off
```

`--size` takes 320x320 to 3840x2160 and `--hz` 24 to 500. `--ratio` (for example `16:9`) only selects the entry shown
in the settings window. `--set` returns before the display has changed.

## Test

```sh
./test/run.sh
```

Runs `vdisplay-for-client.sh` with stand-ins for VDisplay and `osascript` in a temporary home directory. It does not
touch any display.
