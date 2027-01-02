# Contributing to Farshine

Pull requests from people and from LLMs are equally welcome, and the same rules apply to both. They cover this
repository, the host, and the client, [farshine-client](https://github.com/yukij3/farshine-client).

Send pull requests against `master`. Problems with anything Farshine adds belong in these two repositories, not with the
Sunshine or Moonlight projects.

## Keep existing features working

Everything the host and client do today should still work after your change. The
[features table](README.md#features-by-client) and the list under it show what that is.

## Keep versions compatible

The host and the client are updated separately. Older versions of the other side, plain Sunshine and official Moonlight
must keep working as they do today.

This is how the code does it now:

- The stream itself is the ordinary Moonlight protocol. [Clipboard](docs/clipboard.md),
  [microphone](docs/microphone.md) and [trackpad gestures](docs/trackpad.md) each use a separate connection to the HTTPS
  port. Official Moonlight never opens them, and Farshine gives up on them when the host is plain Sunshine.
- Each connection names its protocol version in the `Upgrade` header: `sunshine-clipboard/1`,
  `sunshine-microphone/1` and `sunshine-trackpad/1`.
- Receivers skip frame types and clipboard formats they don't know, so version 1 can grow by adding them.
- The trackpad host first sends a version number and capability bits. A client gives up on a number it doesn't know and
  sends only what the host offers, so add a new ability as a new bit and leave the number alone.
- A change that an older peer would misread needs a new protocol version, served next to the old one. A host answers
  400 to a version it doesn't know and the client then does without the feature, so a newer client also has to fall back
  to version 1.
- The host also answers Apollo-style text clipboard requests, which Artemis uses.
- The host keeps Sunshine's app name and bundle identifier, and the client shares official Moonlight's settings, so
  pairings and macOS permissions carry over.

A protocol change often has to land in several places: the host (`src/`), its page in `docs/`, the client
(`app/streaming/extensions`) and the Windows companion (`tools/clipboard-companion`). The
[published releases](https://github.com/yukij3/farshine/releases) are handy older versions to test against.

## Keep upstream updates easy

Both projects go on taking updates from [Sunshine](https://github.com/SunshineStream/Sunshine) and
[moonlight-qt](https://github.com/moonlight-stream/moonlight-qt). Put new code in small modules of its own and keep
edits to upstream files narrow. Don't reformat or reorganize upstream code that you aren't otherwise changing.

- Host: clipboard, microphone and trackpad have their own files in `src/`, share `src/push_channel.*`, keep their macOS
  code in `src/platform/macos/` and are wired in from `src/nvhttp.cpp`. Fixes to a dependency are patches in `patches/`.
- Client: the stream extensions live in `app/streaming/extensions`, added by `extensions.pri` and guarded by
  `HAVE_STREAM_EXTENSIONS`, with a few hooks in files like `session.cpp`.

## A new operating system gets every feature

Farshine is for macOS and Windows, and no other system is supported today. The [platform table](README.md#platforms)
shows what is ready. Support for a system has to bring every existing feature that is technically possible there. If
something can't be done, the pull request says what and why.

These are the places a port plugs in. Not every feature sits behind them, so go through the features above too.

- Host: `make_clipboard()`, `make_microphone_output()` and `make_trackpad_injector()` in `src/platform/common.h`, and
  an equivalent of the [virtual display](docs/virtual_display.md) and the virtual microphone in `tools/`.
- Client: `IClipboard::createSystemClipboard()` and `ITrackpadCapture::create()`.

## Don't make it slower

A change must not cost performance, above all encoding speed and latency. If you touch the streaming path (capture,
encoding, sending, receiving, decoding, rendering or input), or add anything that runs during a stream, put before and
after numbers in the pull request.

Turn on the performance stats in Farshine or official Moonlight (Control+Option+Shift+S on a Mac, Ctrl+Alt+Shift+S on
Windows) and compare:

- Host processing latency, average and max: from capturing a frame until the host sends it, encoding included.
- Incoming frame rate from network: whether the host still delivers the frame rate you asked for.
- Average decoding time, frame queue delay and rendering time: the client's side.
- Frames dropped.

When a stream ends, the client also writes totals for the whole session to its log under `Global video stats`. On a Mac
the log is `/tmp/Moonlight-*.log`.

Use the same machines, network, resolution, frame rate, codec, bitrate and settings for both runs, and put something on
the host's screen that changes every frame, such as a frame rate test page. A still desktop sends few frames and tells
you little. Say what you measured on, as [our measurements](docs/macos_upgrade.md#measured) do.

## Give a reason for a new dependency

Say in the pull request what it does that the platform, the standard library and the dependencies already here can't.

## Write code for this project

Don't copy code in from other repositories wholesale. If a small part really has to be taken, check that its licence
allows it in a [GPLv3](LICENSE) project, as both repositories are. Name the source next to the code and keep its
copyright and licence notices. Merging updates from Sunshine or moonlight-qt is a different thing: Farshine is forked
from them.

## Keep working notes out

Plans, design notes and agent reports don't belong in the repositories. Documentation for users and for client authors
does.

## Build and test

Build the host as described in [Building](README.md#building). The C++ tests go into a build directory of their own:

```sh
# The same settings as scripts/build-install.sh, with the tests on.
icu="$(brew --prefix "$(brew deps --installed boost | grep -m1 '^icu4c')")"
cmake -S . -B cmake-build-tests -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_DOCS=OFF \
  -DICU_ROOT="$icu" -DCMAKE_EXE_LINKER_FLAGS="-L$icu/lib" \
  -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
  -DQt6_DIR="$(brew --prefix qtbase)/lib/cmake/Qt6" \
  -DQt6Svg_DIR="$(brew --prefix qtsvg)/lib/cmake/Qt6Svg"
cmake --build cmake-build-tests
(cd cmake-build-tests/tests && ./test_sunshine)
```

The tests that post a real gesture or play into a real audio device are skipped unless you set
`SUNSHINE_TEST_TRACKPAD_GESTURE` or `SUNSHINE_TEST_MIC_DEVICE`.

The other parts have their own scripts:

```sh
npm ci --ignore-scripts && npm test    # web UI tests
tools/virtual-display/test/run.sh      # tests of the virtual display's prep script
tools/virtual-mic/test/run.sh          # microphone driver tests
tools/clipboard-companion/build.sh     # builds the Windows companion, needs the .NET 8 SDK or newer
```

The companion has no unit tests. Its [README](tools/clipboard-companion/README.md#use) describes the diagnostics.

Add or update a test for behavior you change, where it can be tested.

## Code

- C, C++ and Objective-C follow `.clang-format`. With [uv](https://docs.astral.sh/uv/), run `uv sync --locked`, then
  `uv run --locked --no-sync lb-update-clang-format`. It rewrites all of `src`, `tests` and `tools`, so keep only the
  changes to your own work.
- Document new code with Doxygen comments, like the code around it.
- Tests include `tests/tests_common.h` instead of `<gtest/gtest.h>`.
- A new setting goes into `src/config.cpp`, the web UI, `en.json` and [docs/configuration.md](docs/configuration.md). A
  test checks that they agree.
- Add new web UI text in English to `src_assets/common/assets/web/public/assets/locale/en.json`. The other locale files
  come from upstream, so leave them unless translating is the point of your pull request.
