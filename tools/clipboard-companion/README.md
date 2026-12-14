# Sunshine clipboard companion (Windows)

Adds clipboard sharing to Moonlight on Windows: while a Moonlight stream to a Sunshine host with clipboard sharing
is open, text, images, HTML and RTF copied on either side can be pasted on the other. It also offers the PC's
microphone to the host: apps on the host that record from the "Sunshine Microphone" device hear the PC's microphone.

It needs no configuration. It reads the client certificate, private key and pinned host certificates that Moonlight
stored when you paired it, finds the host from Moonlight's stream window, and connects to the host's GameStream HTTPS
port with that identity. See [docs/clipboard.md](../../docs/clipboard.md) for the design and the protocol.

## Microphone

While the stream is open, a second channel (`GET /actions/microphone`, upgraded to `sunshine-microphone/1`) connects
the same way. The microphone is opened only while the host asks for it (when an app on the host records from its
virtual microphone) and is closed when the host stops asking, the connection drops, the stream ends or the companion
exits, so Windows' microphone-in-use indicator is on only while it is really used. Audio goes out as 10 ms frames of
48 kHz mono 16-bit PCM; if the network stalls, at most ~200 ms is queued and older audio is dropped.

- It records from Windows' default recording device, or from the first device whose name contains `mic.device`
  (case-insensitive; Windows reports at most 31 characters of a name, see `--mic-probe` for the list).
- Windows' privacy settings must allow it: Settings > Privacy & security > Microphone > "Let desktop apps access your
  microphone". When they do not, the log says so.
- If the host has microphone passthrough turned off (HTTP 403) or is an older Sunshine without it (404), the companion
  logs that once and asks again only every few minutes (or when a new stream starts).
- A missing or unplugged microphone is logged and retried while the host wants audio.

## Use

- Install: run `SunshineClipboard.exe` (per user, no administrator rights; copies itself to
  `%LOCALAPPDATA%\SunshineClipboard` and starts at logon, hidden).
- Remove: `SunshineClipboard.exe --uninstall`.
- Scripts and SSH: add `--quiet` to either command to suppress the message box.
- Log: `%LOCALAPPDATA%\SunshineClipboard\clipboard.log` (sizes and timings only, never clipboard contents).
- Optional `%LOCALAPPDATA%\SunshineClipboard\config.json`, re-read when it changes:
  `{"push_on_connect": true, "max_bytes": 33554432, "formats": {"text": true, "image": true, "html": true, "rtf": true},
  "mic": {"enabled": true, "device": "", "tone_hz": 0}}`. `mic.enabled: false` turns the microphone channel off;
  `mic.tone_hz` above 0 sends a test tone instead of the microphone (see below).

Diagnostics: `--hosts <out.json>` writes the paired hosts and addresses found in Moonlight's settings (no keys or
certificates). `--probe <out.json> [host:port]` opens the clipboard channel to every paired host (or to the given
address), pings it and writes what the host answered, for example `HTTP 409` when no stream is running; it does not
touch the clipboard. It does the same for the microphone channel (`mic_result`, `mic_ping_ms`) without opening the
microphone. `--dump <out.json>`, `--set-text <file>`, `--set-html <file>` and `--set-image <png>` read or set the clipboard; run them in
the desktop session (for example from a one-shot scheduled task), not over SSH.

Microphone diagnostics:

- `--mic-probe <out.json> [--mic-device <name>]` records 2 s from the selected device and writes the device list, the
  device used, peak and RMS level in dBFS, and whether Windows' privacy settings block desktop apps. Works over SSH.
- `--mic-tone <hz>` (or `SUNSHINE_MIC_TONE=<hz>`, or `mic.tone_hz` in config.json): with `--run` or `--mic-run`, sends
  a sine at -12 dBFS instead of the microphone whenever the host asks for audio, so the whole chain can be checked
  without anyone speaking. The log says `TEST TONE MODE` when it is on.
- `--mic-run <out.log> [host:port] [seconds]` runs only the microphone channel (default 30 s) and logs to the given
  file, without the logon task's daemon. With `host:port`, it connects there and checks the first paired host's pinned
  certificate. [test/fake_mic_host.py](test/fake_mic_host.py) is a scripted fake host for it: run it on a machine
  with the host's certificate and key (`--cert`, `--key`, `--port`, `--tone <hz>` to check a test tone), then
  `--mic-run test.log <that machine>:<port> 50 --mic-tone 1000` on the PC; it checks HELLO, PING/PONG, START/STOP,
  frame size and rate, tone level and frequency, the 15 s link check and reconnects, and prints PASS/FAIL lines.
  `--refuse 403|404` checks the long backoff instead.

## Build

With the .NET 8 SDK or newer, on any OS:

```sh
./build.sh                    # out/SunshineClipboard.exe (about 0.2 MB), needs the .NET 8 Desktop Runtime
./build.sh --self-contained   # out/SunshineClipboard.exe (about 65 MB), no runtime needed
```
