#!/usr/bin/env python3
"""Fake Sunshine host for the companion's microphone channel (sunshine-microphone/1).

Serves TLS with a given certificate (use the real host's cert and key so the companion's pinning passes; client
certificates are not checked), answers the upgrade and runs a scripted test against the companion:

  connection 1: 409 (stream not started yet)          -> the companion retries after ~2 s
  connection 2: 101, then checks HELLO, PING/PONG, an unknown frame type, ERROR, START -> audio (count, size, level,
                frequency), STOP -> audio stops, START again, then the fake host goes silent -> the companion must
                drop the link after ~15 s and reconnect
  connection 3: 101, START, then the fake host closes the socket mid-stream -> the companion must reconnect
  connection 4: 101, the companion's own PINGs arrive every ~5 s; ends the test

  --refuse 403|404: answer every connection with that code instead and report how often the companion retries.

Run the companion with: SunshineClipboard.exe --mic-run <log> <this-host>:<port> <seconds> [--mic-tone 1000]
"""
import argparse, json, math, socket, ssl, struct, sys, threading, time

HELLO, START, STOP, AUDIO, ERROR, PING, PONG = 1, 2, 3, 4, 5, 6, 7
results = []


def check(name, ok, detail=""):
    results.append((name, bool(ok)))
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""), flush=True)


class Conn:
    def __init__(self, s):
        self.s, self.buf, self.closed_at = s, b"", None

    def _fill(self, timeout):
        self.s.settimeout(timeout)
        d = self.s.recv(65536)
        if not d:
            raise EOFError("client closed")
        self.buf += d

    def head(self, timeout=10):
        while b"\r\n\r\n" not in self.buf:
            self._fill(timeout)
        h, self.buf = self.buf.split(b"\r\n\r\n", 1)
        return h.decode("latin1")

    def frame(self, timeout):
        """(type, body) or None on timeout."""
        end = time.monotonic() + timeout
        try:
            while len(self.buf) < 5 or len(self.buf) < 4 + struct.unpack(">I", self.buf[:4])[0]:
                left = end - time.monotonic()
                if left <= 0:
                    return None
                self._fill(left)
        except socket.timeout:
            return None
        n = struct.unpack(">I", self.buf[:4])[0]
        t, body, self.buf = self.buf[4], self.buf[5:4 + n], self.buf[4 + n:]
        return t, body

    def send(self, t, body=b""):
        self.s.sendall(struct.pack(">IB", len(body) + 1, t) + body)

    def collect(self, seconds, answer_pings=True):
        """All frames for some seconds, answering the client's PINGs."""
        out, end = [], time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            try:
                f = self.frame(left)
            except (EOFError, OSError):
                self.closed_at = time.monotonic()
                break
            if f is None:
                break
            if f[0] == PING and answer_pings:
                self.send(PONG, f[1])
            out.append((time.monotonic(), f[0], f[1]))
        return out


def analyze(pcm):
    n = len(pcm) // 2
    s = struct.unpack(f"<{n}h", pcm[:2 * n])
    peak = max(abs(v) for v in s) or 1
    rms = math.sqrt(sum(v * v for v in s) / n) or 1
    crossings = sum(1 for a, b in zip(s, s[1:]) if a < 0 <= b)
    return 20 * math.log10(peak / 32768), 20 * math.log10(rms / 32768), crossings / (n / 48000)


def upgrade(c, code, path_ok):
    req = c.head()
    lines = req.split("\r\n")
    hdr = {k.strip().lower(): v.strip() for k, v in (l.split(":", 1) for l in lines[1:] if ":" in l)}
    path_ok.append(lines[0].startswith("GET /actions/microphone ") and hdr.get("upgrade") == "sunshine-microphone/1"
                   and "upgrade" in hdr.get("connection", "").lower())
    if code == 101:
        c.s.sendall(b"HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: sunshine-microphone/1\r\n\r\n")
    else:
        c.s.sendall(f"HTTP/1.1 {code} X\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".encode())


def scripted(n, c, args):
    path_ok = []
    if n == 1:
        upgrade(c, 409, path_ok)
        check("request line and Upgrade headers", path_ok[0])
        return
    upgrade(c, 101, path_ok)
    if n == 2:
        f = c.frame(5)
        check("HELLO is the first frame", f and f[0] == HELLO, f and f[0])
        hello = json.loads(f[1]) if f and f[0] == HELLO else {}
        check("HELLO body", {k: hello.get(k) for k in ("rate", "channels", "format", "frame_ms")} ==
              {"rate": 48000, "channels": 1, "format": "s16le", "frame_ms": 10} and hello.get("client"), hello)
        c.send(PING, b"fake-ping-1")
        got = [x for x in c.collect(2) if x[1] == PONG]
        check("PONG echoes the PING body", got and got[0][2] == b"fake-ping-1")
        c.send(99, b"unknown frame, must be skipped")
        c.send(ERROR, "fake host test error".encode())
        frames = c.collect(1)
        check("no audio before START", not [x for x in frames if x[1] == AUDIO])
        t0 = time.monotonic()
        c.send(START)
        frames = c.collect(3)
        audio = [x for x in frames if x[1] == AUDIO]
        first = audio[0][0] - t0 if audio else None
        check("audio after START", len(audio) > 0, f"first frame after {first and round(first * 1000)} ms")
        check("every AUDIO frame is 960 bytes", audio and all(len(x[2]) == 960 for x in audio))
        rate = len(audio) / (audio[-1][0] - audio[0][0]) if len(audio) > 1 else 0
        check("about 100 frames per second", 85 <= rate <= 115, f"{len(audio)} frames, {rate:.1f}/s")
        if audio:
            peak, rms, hz = analyze(b"".join(x[2] for x in audio[10:]))
            print(f"      level: peak {peak:.1f} dBFS, rms {rms:.1f} dBFS, ~{hz:.0f} Hz", flush=True)
            if args.tone:
                check("tone level -12 dBFS peak", abs(peak + 12) < 0.3, f"{peak:.2f}")
                check(f"tone frequency {args.tone} Hz", abs(hz - args.tone) < args.tone * 0.02, f"{hz:.1f}")
        c.send(STOP)
        ts = time.monotonic()
        frames = c.collect(2)
        late = [x for x in frames if x[1] == AUDIO and x[0] - ts > 0.25]
        check("audio stops after STOP", not late, f"{len(late)} frames later than 250 ms")
        c.send(START)
        frames = c.collect(1.5)
        check("audio resumes after a second START", len([x for x in frames if x[1] == AUDIO]) > 50)
        # Go silent: no PONGs, nothing at all. The companion must give up after ~15 s.
        ts = time.monotonic()
        frames = c.collect(25, answer_pings=False)
        pings = [x[0] - ts for x in frames if x[1] == PING]
        check("client PINGs every ~5 s", len(pings) >= 2 and all(4 <= b - a <= 6.5 for a, b in zip(pings, pings[1:])),
              [round(p, 1) for p in pings])
        gone = c.closed_at - ts if c.closed_at else None
        check("client drops a silent host after ~15 s", gone is not None and 12 <= gone <= 17,
              f"closed after {gone:.1f} s" if gone else "still open")
        return
    if n == 3:
        f = c.frame(5)
        check("HELLO again after reconnect", f and f[0] == HELLO)
        c.send(START)
        frames = c.collect(1)
        check("audio on the new session", len([x for x in frames if x[1] == AUDIO]) > 50)
        c.s.shutdown(socket.SHUT_RDWR)
        return
    if n == 4:
        f = c.frame(5)
        check("reconnects after the host closed the socket", f and f[0] == HELLO)
        frames = c.collect(1)
        check("no audio without START on the new session", not [x for x in frames if x[1] == AUDIO])
        print("DONE", flush=True)
        done.set()


def refuse(n, c, code, first_at):
    path_ok = []
    upgrade(c, code, path_ok)
    t = time.monotonic() - first_at
    print(f"connection {n} at {t:.1f} s answered {code}", flush=True)


done = threading.Event()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cert", required=True)
    ap.add_argument("--key", required=True)
    ap.add_argument("--port", type=int, default=48123)
    ap.add_argument("--tone", type=float, default=0, help="expected test tone in Hz (companion run with --mic-tone)")
    ap.add_argument("--refuse", type=int, default=0)
    ap.add_argument("--timeout", type=float, default=120)
    args = ap.parse_args()
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(args.cert, args.key)
    srv = socket.create_server(("0.0.0.0", args.port))
    srv.settimeout(1)
    print(f"listening on {args.port}", flush=True)
    n, start = 0, time.monotonic()
    while not done.is_set() and time.monotonic() - start < args.timeout:
        try:
            raw, _ = srv.accept()
        except socket.timeout:
            continue
        n += 1
        try:
            with ctx.wrap_socket(raw, server_side=True) as s:
                c = Conn(s)
                if args.refuse:
                    refuse(n, c, args.refuse, start)
                else:
                    scripted(n, c, args)
        except Exception as e:  # noqa: BLE001 - report and keep serving
            print(f"connection {n}: {type(e).__name__}: {e}", flush=True)
    if args.refuse:
        print(f"{n} connection(s) in {time.monotonic() - start:.0f} s", flush=True)
        return 0
    failed = [r for r in results if not r[1]]
    print(f"{len(results) - len(failed)}/{len(results)} checks passed" + ("" if done.is_set() else " (test did not finish)"))
    return 0 if not failed and done.is_set() else 1


if __name__ == "__main__":
    sys.exit(main())
