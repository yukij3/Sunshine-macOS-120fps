# Trackpad gestures

A Mac client can send its trackpad to a Mac host as real gestures: smooth scrolling with phases and momentum, pinch,
rotate, smart zoom, and the multi-finger swipes behind Mission Control and Spaces. Standard GameStream input has only
wheel deltas, so this uses a push channel next to the clipboard (docs/clipboard.md) and microphone channels.

Clients without the channel (official Moonlight on any system) keep the standard wheel packets. Nothing changes for them.

## Channel

Open TLS to the GameStream HTTPS port (47984 by default) with the paired client certificate, verify the pinned host
certificate, then send `GET /actions/trackpad` with `Connection: Upgrade` and `Upgrade: sunshine-trackpad/1`. Status
codes, authorization and the active-stream requirement are those of the clipboard channel (101, 400, 401, 403, 404, 409).

Frames are `u32be length | u8 type | body`; `length` counts type and body. Largest body: 1024 bytes. Integers are
big-endian. Unknown types are skipped, and extra bytes after a known body are ignored.

| Type | Name | Direction | Body |
|---|---|---|---|
| 1 | HELLO | host to client, first frame | `u16 version` (1), `u32 capabilities` |
| 2 | SCROLL | client to host | `u8 phase`, `u8 momentum phase`, `i32 dx`, `i32 dy` in 1/256 point |
| 3 | MAGNIFY | client to host | `u8 phase`, `i32 delta` in 1/65536 |
| 4 | ROTATE | client to host | `u8 phase`, `i32 delta` in 1/65536 degree |
| 5 | SMART_ZOOM | client to host | empty |
| 6 | SWIPE | client to host | `u8 kind`, `u8 phase`, `i32 progress` in 1/65536 (cumulative), `i32 velocity` in 1/65536 per second |
| 7 | PING | both | any bytes |
| 8 | PONG | both | the PING's bytes |

- Capability bits: 0 scroll, 1 magnify, 2 rotate, 3 smart zoom, 4 swipe. The client sends only what the host offers and
  uses standard wheel packets when scroll is not offered or the channel is down.
- Phases: 0 none, 1 began, 2 changed, 3 ended, 4 cancelled, 5 may begin.
- Swipe kinds: 1 horizontal (Spaces), 2 vertical (Mission Control, App Expose), 3 pinch (Launchpad, show desktop).
- Signs are those of the client's NSEvent after its own natural-scrolling setting. The host applies no inversion.
  Swipe progress is positive to the right, up, and for spreading fingers.
- Swipe signs mean finger direction: positive horizontal goes to the previous Space. Progress 1.0 is a full swipe.
- The began frame of a swipe carries the distance so far, never 0: macOS picks between Mission Control and App Expose
  by the direction of the first event, and ignores a vertical swipe that begins without one.
- The client decides how a swipe ends. `ended` completes it, however small the progress; `cancelled` snaps back.
- A truncated body closes the channel. Unknown phases or kinds are skipped, and so are scroll frames that set both the
  phase and the momentum phase.

## Rules

- A gesture never stays open. The host cancels it when the channel closes, the stream ends, or 500 ms pass without a
  frame for a swipe, magnify or rotate (held fingers: every 100 ms the client repeats the swipe progress, or sends a zero delta). The client
  sends cancelled when its window loses focus.
- TCP_NODELAY on both ends. When the connection lags, the client merges queued "changed" frames (sum deltas, keep the
  latest progress) and never drops began, ended or cancelled.
- One channel per client certificate; a new one replaces the old one. PING every 15 s, closed after 45 s of silence.
- Host option `trackpad_gestures` (default enabled). Input obeys the same permission as the mouse.
