# Trackpad gestures

A Mac client can send its trackpad to a Mac host as real gestures: smooth scrolling with phases and momentum, pinch,
rotate, smart zoom, and the multi-finger swipes behind Mission Control and Spaces. A Windows host plays the gestures
that Windows has an equivalent for (see [Windows hosts](#windows-hosts)). Standard GameStream input has only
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

## Windows hosts

A Windows host offers scroll, magnify and swipe. It does not offer rotate and smart zoom, because Windows apps have no
common input for them.

| Gesture | Input on the host |
|---|---|
| Scroll, with momentum | Mouse wheel in fine steps, vertical and horizontal. 60 points are one notch. With `high_resolution_scrolling = disabled`, whole notches only. |
| Magnify | Mouse wheel with Ctrl held, which zooms in browsers, Office, Explorer and most editors. One notch stands for 10 %. |
| Horizontal swipe | Previous or next virtual desktop (Ctrl+Win+Left, Ctrl+Win+Right) |
| Vertical swipe up | Task View (Win+Tab) |
| Vertical swipe down | Closes Task View, or else shows the desktop (Win+D) |
| Pinch swipe, fingers spreading | Shows the desktop (Win+D) |
| Pinch swipe, fingers closing | Start menu (Win) |

- Swipes act when they end. Windows cannot follow the fingers, and a cancelled swipe does nothing.
- Ctrl is the only key that is held during a gesture, from the first zoom step of a pinch to its end. It is released
  when the pinch ends or is cancelled, the channel closes, or the client goes quiet for 500 ms. The shortcuts are
  pressed and released in one step.
- A shortcut is not pressed while another modifier key is held, since it would mean something else. Without
  `keyboard = enabled`, swipes are not offered.
- Windows does not pass input from Sunshine to a User Account Control prompt or to the lock screen unless Sunshine runs
  as the installed service.

The input is made with `SendInput`, like the rest of Sunshine's mouse and keyboard input without the Virtual HID
Broker. No driver and no hook is involved. Windows 10 and the released versions of Windows 11 have no documented way
for a program to create touchpad contacts without a driver: `CreateSyntheticPointerDevice` accepts only touch and pen.
Microsoft describes touchpad injection (`CreateSyntheticPointerDevice2`, `InjectTouchpadAction`) in pre-release
documentation for Windows 11, so a later version may use it there.
