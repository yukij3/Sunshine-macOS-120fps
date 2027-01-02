# Linked Sunshine + Moonlight project: design

Approved in conversation on 2027-01-02.

**Why.** Working on a headless Mac from a MacBook should feel local: shared clipboard, real trackpad gestures, a stream
that stays usable on bad networks. Existing Windows clients must keep working unchanged.

**Approach.** Two forks, one project. This repository is the hub (host, protocol docs, tools, releases); the Moonlight
fork is the submodule `client/`. Clipboard and gestures are built into the client. Rejected: a separate macOS
companion (extra process and an Accessibility grant) and keyboard shortcuts instead of gestures (no animation;
kept as the fallback if native swipes prove unreliable).

**Host.** `/actions/trackpad` channel (docs/trackpad.md), native gesture injection, and sub-pixel remainder in the
standard wheel path. A full wheel detent must produce exactly the same event as before.

**Client.** Based on moonlight-qt v6.2.0. Extensions in `app/streaming/extensions/`, macOS only for now, so the Windows
companion never competes with a built-in clipboard. Uses Moonlight's own pairing. Hosts without the channels: silent
fallback. Clipboard skips items that came through Apple's Universal Clipboard. The app installs next to the official
Moonlight and shares its settings and pairing.

**Non-goals.** Windows/Linux client features, changing macOS settings from the app, file transfer.
