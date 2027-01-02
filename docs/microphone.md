# Microphone passthrough

Sunshine on macOS can play the microphone of a paired client into the Mac while it streams. Apps on the Mac (a
browser, Discord, Zoom, a game's voice chat) pick **Sunshine Microphone** as their microphone and hear the PC's
microphone.

A Windows host can do the same with a virtual audio cable that you install yourself (see
[Windows hosts](#windows-hosts)).

Moonlight itself does not send its microphone. On Windows, the clipboard companion sends it over the same kind of
channel as the clipboard, reusing the identity Moonlight created when you paired it with the host.

## Setup

1. Host: install the Sunshine Microphone driver from `tools/virtual-mic`:

   ```sh
   cd tools/virtual-mic
   ./build.sh            # or SIGN_IDENTITY="<identity>" ./build.sh
   sudo ./install.sh     # copies it to /Library/Audio/Plug-Ins/HAL and restarts coreaudiod
   ```

   It adds two devices: **Sunshine Microphone** (an input that apps record from) and a hidden output,
   **Sunshine Microphone Feed**, that Sunshine plays into. Both are mono, 48 kHz. Sunshine may keep running while the
   driver is installed; it notices the new devices.
2. Host: microphone passthrough is on by default (`mic_passthrough = enabled`; Web UI: **Configuration > Input >
   Microphone Passthrough**). No new port is opened.
3. Pair Moonlight with the host as usual and install the companion on the PC (see [Clipboard sharing](clipboard.md)).
4. In the app on the Mac, choose **Sunshine Microphone** as the microphone. macOS asks each app for microphone
   permission separately (**System Settings > Privacy & Security > Microphone**); Sunshine itself needs none.

The PC's microphone is opened only while an app on the Mac records from Sunshine Microphone, and closed about two
seconds after the last one stops, so the microphone-in-use indicator on the PC is on only while it is really used.

Use headphones on the PC. With speakers, the host audio that Moonlight plays reaches the PC's microphone and the
people you talk to hear themselves.

### Without the driver

`mic_device` sends the microphone to another output device instead, for example a loopback device such as
`mic_device = BlackHole 16ch`. Apps then record from that device's input. The microphone goes to channels 1 and 2,
other channels get silence. The device must run at 48 kHz (Audio MIDI Setup). Sunshine asks the client to send audio
as soon as it connects, since it cannot tell whether something records from another device.

Do not use the same device as `audio_sink`: Sunshine would capture the client's own voice and stream it back.
Sunshine refuses that combination and uses the system audio tap instead.

## Windows hosts

Windows apps record only from recording devices, and only a driver can add one. Sunshine does not include or install
such a driver. If you already have a virtual audio cable, Sunshine can play the client's microphone into it:

1. Find the playback side of the cable with `tools\audio-info.exe`, for example
   `CABLE Input (VB-Audio Virtual Cable)`.
2. Set it as `mic_device` (Web UI: **Configuration > Input > Microphone Passthrough Device**) and restart Sunshine.
3. In the app on the host, choose the recording side of the cable as the microphone, for example `CABLE Output`.

Without `mic_device`, microphone passthrough is unsupported on Windows and the host answers the channel with `403`.

- Windows converts the audio to the format of the device, so its sample rate does not matter.
- Sunshine cannot tell whether an app records from the cable. The client's microphone is open for as long as the
  client is connected, and so is its microphone-in-use indicator.
- Sunshine refuses the default playback device and the devices set as `audio_sink` and `virtual_sink`, because it
  streams their sound and the client would hear itself. Some cables make themselves the default device when they are
  installed: change that in **Settings > System > Sound**.

## How it works

The diagram shows a macOS host.

```
 Windows PC                                          Sunshine host (macOS)
 companion                                           nvhttp HTTPS port (47984)
   reads Moonlight's certificate,                      TLS client verification: paired clients only
   key and pinned host certificate                     GET /actions/microphone + Upgrade -> 101
   hello (48 kHz mono s16le)               =====>      waits until an app records from Sunshine Microphone
   opens the microphone on START          <=====       START
   10 ms audio frames                      =====>      jitter buffer (30 ms) -> CoreAudio IOProc
                                                       -> Sunshine Microphone Feed -> Sunshine Microphone
   closes the microphone on STOP          <=====       STOP, 2 s after the last app stopped recording
```

- **Authorization.** The same as the clipboard: the GameStream HTTPS port accepts only certificates of paired,
  enabled clients, and the host accepts the channel only while that certificate has a stream that is starting or
  running. It closes the channel when the stream ends, the client is unpaired or disabled, or microphone passthrough
  is turned off (checked every 5 seconds). One client at a time: a new connection replaces the previous one.
- **When audio flows.** The host watches whether any app records from Sunshine Microphone (CoreAudio's
  "running somewhere" property, with a listener, no polling) and whether the driver's devices come and go. The
  output into the feed device runs only between START and STOP, so the driver idles otherwise.
- **Latency and drift.** Received audio goes into a 30 ms jitter buffer. If more than 150 ms piles up (the PC's and
  the Mac's clocks drift apart, or a burst arrives after a network hiccup), the oldest audio is dropped down to 30 ms.
  If the buffer runs dry, the host plays silence and buffers 30 ms again.
- **No echo through the stream.** Sunshine leaves its own output out of the system audio tap it streams, so the
  client never hears its own voice in the game audio, whatever `audio_sink` says. It also never captures Sunshine
  Microphone, or the device named by `mic_device`, as `audio_sink`.
- **Logs.** Lines start with `microphone:`: connected, started, stopped (frames, underruns, drops, average buffer),
  disconnected and why. Audio content is never logged.

## Troubleshooting

| Symptom | Check |
|---------|-------|
| The app hears nothing, no `microphone:` lines in the host log | The companion runs on the PC and a stream is open; its log shows the microphone channel. |
| `output device "Sunshine Microphone Feed" not found` | Install the driver (`tools/virtual-mic/install.sh`), or set `mic_device`. The client stays connected and starts once the device appears. |
| `connected` but never `started` | No app records from Sunshine Microphone. Pick it as the input in the app. |
| `cannot play into ...: the device runs at 44100 Hz` | Set the device to 48000 Hz in Audio MIDI Setup. |
| The app hears silence although `started` is logged | macOS microphone permission for that app (System Settings > Privacy & Security > Microphone), and the PC's own microphone privacy settings. |
| Many underruns in `stopped (...)` | Network loss or Wi-Fi power saving on the PC; prefer Ethernet. |
| The other side hears an echo | Use headphones on the PC. |

## Protocol

For client authors. The channel shares its framing and authorization with the [clipboard channel](clipboard.md);
frame types are numbered separately.

1. Open TLS to the host's GameStream HTTPS port (HTTP port − 5; 47984 by default), presenting the client
   certificate used for pairing. Verify the host certificate against the one pinned while pairing.
2. Send:

   ```
   GET /actions/microphone HTTP/1.1
   Host: <host>:<port>
   Connection: Upgrade
   Upgrade: sunshine-microphone/1
   ```

3. Wait for the response before sending anything else.
   - `101 Switching Protocols` with `Upgrade: sunshine-microphone/1`: the channel is open.
   - `409`: paired, but the client has no active stream yet; retry in a few seconds.
   - `403`: microphone passthrough is turned off on the host, or the host's platform does not support it.
   - `401`: not a paired client. Sunshine's TLS layer may also answer an untrusted client with `200` and an XML body
     whose `status_code` is `401`.
   - `400` / `404`: the host does not support this protocol version.
4. After `101`, both sides exchange frames: `u32be length | u8 type | body`, where `length` counts the type byte and
   the body. Unknown frame types must be skipped. A body larger than 64 KB closes the connection.

| Type | Name | Direction | Body |
|------|------|-----------|------|
| 1 | HELLO | client → host, first | UTF-8 JSON: `{"rate":48000,"channels":1,"format":"s16le","frame_ms":10,"client":"<name>"}` |
| 2 | START | host → client | empty: open the microphone and start sending audio |
| 3 | STOP  | host → client | empty: close the microphone and stop sending |
| 4 | AUDIO | client → host | interleaved PCM, s16le, mono, 48 kHz; normally 10 ms (960 bytes); any multiple of 2 bytes is accepted |
| 5 | ERROR | either | UTF-8 text, informational |
| 6 | PING  | either | any bytes; answered with a PONG carrying the same bytes |
| 7 | PONG  | either | the PING's bytes |

The host accepts only rate 48000, channels 1 and format s16le; any other HELLO gets an ERROR and the connection is
closed. Audio sent before a valid HELLO or outside START/STOP is discarded. If the host cannot play into its output
device it sends an ERROR and keeps the channel open without START; it retries when devices change.

The host pings every 5 seconds and closes a channel that has been silent for 15 seconds; a client should treat a host
that is silent for 15 seconds the same way. Both sides should set TCP_NODELAY.
