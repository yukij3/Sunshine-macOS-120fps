# Clipboard sharing

Sunshine on macOS and Windows can share the clipboard with a paired client while it streams. Copy on one side, paste on the
other: plain text, images (PNG), HTML and RTF, in both directions, up to 32 MB per copy. Files are not shared.

Moonlight itself has no clipboard support. On Windows, a small companion program adds it without any setup of its own:
it reuses the identity Moonlight created when you paired it with the host.

## Setup

1. Host: clipboard sharing is on by default (`clipboard_sync = enabled`; Web UI: **Configuration > Input >
   Clipboard Sharing**). Nothing else to configure. No new port is opened.
2. Pair Moonlight with the host as usual.
3. On the Windows PC that runs Moonlight, run `SunshineClipboard.exe` once. It installs itself for the current user
   (no administrator rights needed) into `%LOCALAPPDATA%\SunshineClipboard` and starts at every logon. It has no
   window. It needs the [.NET 8 Desktop Runtime](https://dotnet.microsoft.com/download/dotnet/8.0) unless you use the
   self-contained build.

That's all. While a Moonlight stream window is open, the companion connects to that host and keeps both clipboards
in sync. When the stream window closes, it disconnects and goes idle.

To remove the companion, run `SunshineClipboard.exe --uninstall`. To install or remove it from a script or over SSH,
add `--quiet` (no message box). Its log is `%LOCALAPPDATA%\SunshineClipboard\clipboard.log`; it records sizes and
timings, never clipboard contents. The host logs the same way, with lines that start with `clipboard:`.
`SunshineClipboard.exe --probe result.json` checks whether each paired host accepts the PC, without touching the
clipboard.

## How it works

```
 Windows PC                                          Sunshine host (macOS or Windows)
 Moonlight  --- pairing (once) ---------------------> trusts Moonlight's client certificate
 SunshineClipboard.exe                               nvhttp HTTPS port (47984)
   reads Moonlight's certificate,                      TLS client verification: paired clients only
   key and pinned host certificate                     GET /actions/clipboard + Upgrade -> 101
   connects while the stream window is open  <==== clipboard frames, both directions ====>
   clipboard listener (no polling)                   macOS: NSPasteboard change count, polled every 250 ms
                                                     Windows: clipboard listener (no polling)
                                                     only while a client is connected
```

- **Identity.** Moonlight stores its client certificate and private key, and for every paired host the server
  certificate it pinned while pairing (Windows registry `HKCU\Software\Moonlight Game Streaming Project\Moonlight`,
  values `certificate`, `key` and `hosts\<n>\srvcert`; portable installs keep the same values in
  `Moonlight Game Streaming Project\Moonlight.ini` next to `Moonlight.exe`). The companion reads these and does
  exactly what Moonlight does: it presents Moonlight's certificate and accepts only the host certificate pinned
  while pairing.
- **Which host.** Moonlight titles its stream window `<host name> - Moonlight`. The companion picks the paired
  host with that name and connects to all of its known addresses at once, keeping the first that answers.
- **Authorization on the host.** The channel runs on the GameStream HTTPS port, whose TLS layer already accepts
  only certificates of paired, enabled clients. On top of that, the host accepts the channel only while that same
  certificate has a stream that is starting or running, and closes it when the stream ends, the client is unpaired
  or disabled, or clipboard sharing is turned off (checked every 5 seconds). Unpairing a client in the Web UI is
  enough to cut it off. There is no token or fingerprint to copy.
- **Cost when idle.** Without a connected client the host does not look at the clipboard at all. The companion
  checks for Moonlight's stream window every 2 seconds, which costs microseconds, and has no network connection
  until a stream is open.
- **Loops and echoes.** Each side records the change produced by its own write and ignores it, and keeps a hash
  of the content it last sent or applied, so the same content is never sent back. A local change waits a short
  settle delay before it is read (40 ms on the host, 60 ms in the companion) so apps that write in several steps can
  finish. If a clip arrives while a local copy is pending, the local copy wins.
- **What is sent.** Only the first clipboard item. An image only when it is the primary content (not the picture
  Office adds to a text selection, nor the icon of a copied file). Copies marked transient or auto-generated
  (`org.nspasteboard.*`) are skipped. Copies marked as passwords (`org.nspasteboard.ConcealedType` on macOS,
  `ExcludeClipboardContentFromMonitorProcessing` / `CanIncludeInClipboardHistory = 0` on Windows) are sent with a
  concealed flag, and the receiver marks them the same way so they stay out of clipboard history. Windows has no
  separate mark for transient copies. Apps use the same marks as for passwords, and the older
  `Clipboard Viewer Ignore`, so a Windows host sends all of these as concealed and skips none.
- **On connect.** If the PC clipboard changed while disconnected (for example, you copied something and then
  started the stream), the companion sends it right after connecting. Changes made on the host while no client
  was connected are not sent.

### macOS pasteboard privacy

macOS 15.4 added a "Paste from Other Apps" privacy setting. When macOS enforces it, reading another app's copy
without user interaction can show an alert. Sunshine reads only the change count until something really changed,
reads the data once per change, logs the current setting when a client connects
(`clipboard: pasteboard access: ...`), and stops reading if access is denied. If the alert ever appears, allow it,
and set Sunshine to *Allow* under **System Settings > Privacy & Security > Paste from Other Apps**. The permission is
tied to the app's code signature, so sign every build with the same identity.

### Windows hosts

The installed Sunshine service runs as SYSTEM, in the session that owns the screen. Each Windows session has its own
clipboard, and SYSTEM could use it at any time, so Sunshine checks before every read and every write that:

- the session is the active one and a user is logged on to it,
- the session is not locked,
- the user's desktop receives the input, not the logon screen or a User Account Control prompt.

If one of these is not the case, or Windows does not answer, nothing is read or written. A clip from the client is
then answered with *failed*, and a local copy is not sent later either. The log names the reason, for example
`clipboard: the session is locked, a received copy is not written`. When another user's session comes to the front, the
service restarts Sunshine in that session. The stream and its clipboard channel end, and nothing is carried over.

| Format | Read from | Written as |
|--------|-----------|------------|
| Text | `CF_UNICODETEXT` | `CF_UNICODETEXT` with CR LF line ends |
| PNG | `PNG`, or else a bitmap (`CF_DIBV5`, `CF_DIB`) | `PNG`, and `CF_DIB` on white for apps that do not read PNG |
| HTML | `HTML Format` | `HTML Format` |
| RTF | `Rich Text Format` | `Rich Text Format` |

An app that keeps the clipboard open for longer than half a second makes a read or a write fail. Sunshine uses no
keyboard or message hooks for the clipboard. It owns a hidden window that Windows notifies of changes.

## Apollo and Artemis

[Apollo](https://github.com/ClassicOldSong/Apollo) and its Android client Artemis share text through
`GET /actions/clipboard?type=text` (read the host clipboard) and `POST /actions/clipboard?type=text` (set it) on the
same HTTPS port, authorized by the paired client certificate and an active stream. Sunshine answers these requests
too, with the same status codes (401 not allowed, 403 not streaming, 400 unsupported type), so Artemis's clipboard
actions and its "smart clipboard sync" work with this host. Text set this way is also forwarded to any connected
push channel.

That API is pull-based and text-only: the client decides when to fetch or send, typically when its window gains or
loses focus. The push channel below is what the companion uses: a change is sent within about 300 ms in either
direction, images and rich text survive, and nothing is transferred until something is copied.

## Push channel protocol

Any client can implement it; the host side is in `src/clipboard.cpp`, the Windows client in
`tools/clipboard-companion`.

1. Open TLS to the host's GameStream HTTPS port (HTTP port − 5; 47984 by default), presenting the client
   certificate used for pairing. Verify the host certificate against the one pinned while pairing.
2. Send:

   ```
   GET /actions/clipboard HTTP/1.1
   Host: <host>:<port>
   Connection: Upgrade
   Upgrade: sunshine-clipboard/1
   ```

3. Wait for the response before sending anything else.
   - `101 Switching Protocols` with `Upgrade: sunshine-clipboard/1`: the channel is open.
   - `409`: paired, but the client has no active stream yet; retry in a few seconds.
   - `403`: clipboard sharing is turned off on the host.
   - `401`: not a paired client. Sunshine's TLS layer may also answer an untrusted client with `200` and an XML body
     whose `status_code` is `401`.
   - `400` / `404`: the host does not support this protocol version.
4. After `101`, both sides exchange frames: `u32be length | u8 type | body`, where `length` counts the type byte and
   the body. Unknown frame types must be skipped. Bodies larger than 32 MB + 64 KB close the connection.

| Type | Name | Body |
|------|------|------|
| 3 | CLIP | `u64be id`, `u8 flags` (bit 0: concealed), `u8 count`, then `count` items of `u8 format`, `u32be length`, bytes |
| 4 | ACK  | `u64be id` of the clip, `u8 status`: 0 applied, 1 already present, 2 skipped (newer local copy), 3 failed |
| 5 | PING | any bytes; answered with a PONG carrying the same bytes |
| 6 | PONG | the PING's bytes |

Types 1 and 2 are reserved. Formats: 1 text (UTF-8, LF line endings), 2 PNG, 3 HTML (UTF-8 document or fragment),
4 RTF. Unknown formats are skipped. Items are sorted by format.

The receiver of a CLIP answers with an ACK. The client sends a PING every 15 seconds; the host closes a channel that
has been silent for 45 seconds, and the client reconnects when the host has been silent for 40. The host keeps one
channel per client certificate: a new connection replaces the old one.
