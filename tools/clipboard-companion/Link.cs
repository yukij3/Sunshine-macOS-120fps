using System.Buffers.Binary;
using System.Diagnostics;
using System.Net.Security;
using System.Net.Sockets;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Threading.Channels;

namespace SunshineClipboard;

/// <summary>What differs between the channels that share <see cref="Link"/>'s transport.</summary>
sealed record ChannelSpec
{
    public string Path, Upgrade;
    public string Short, Feature;                   // "clipboard", "clipboard sharing": for log lines
    public byte PingType, PongType;
    public int CheckMs, PingMs, DeadMs;             // link check tick, own PING interval, silence that counts as dead
    public int OffRetryMs, MissingRetryMs;          // after 403 (turned off on the host) and 404 (old host)
    public long MaxFrame;                           // largest accepted length (type + body)
}

/// <summary>
/// One upgraded channel to one Sunshine host: TLS with Moonlight's client certificate on the host's GameStream HTTPS
/// port, the host's certificate pinned to the one Moonlight stored while pairing, then "GET {path}" upgraded to the
/// channel's protocol; frames are "u32be length | u8 type | body". Reconnects with backoff until stopped.
/// Subclasses handle their own frame types; PING/PONG and the link check live here.
/// </summary>
abstract class Link
{
    protected readonly ChannelSpec Spec;
    readonly IReadOnlyList<PairedHost> _hosts;
    readonly X509Certificate2 _clientCert;
    readonly CancellationTokenSource _cts = new();
    readonly SemaphoreSlim _wake = new(0, 1);
    readonly SemaphoreSlim _writeLock = new(1, 1);
    Channel<byte[]> _out;
    SslStream _ssl;
    long _lastRx;
    volatile bool _connected;
    Action _dropNow;
    Task _loop;
    (string Host, int Port, PairedHost Paired)? _lastGood;

    public bool Connected => _connected;
    public string Label { get; private set; } = "";

    protected Link(ChannelSpec spec, IReadOnlyList<PairedHost> hosts, X509Certificate2 clientCert)
    {
        Spec = spec; _hosts = hosts; _clientCert = clientCert;
    }

    public void Start() => _loop = Task.Run(Loop);

    /// <summary>Ends the link; with <paramref name="waitMs"/>, waits that long for the session to wind down.</summary>
    public void Stop(int waitMs = 0)
    {
        _cts.Cancel();
        _dropNow?.Invoke();
        if (waitMs > 0) try { _loop?.Wait(waitMs); } catch { }
    }

    /// <summary>Drops the current session (it reconnects).</summary>
    protected void Drop() => _dropNow?.Invoke();

    /// <summary>After resume or a network change: retry now if disconnected, verify the link if connected.</summary>
    public void Kick()
    {
        if (_connected) { Enqueue(Spec.PingType, PingBody()); return; }
        try { _wake.Release(); } catch (SemaphoreFullException) { }
    }

    protected static byte[] PingBody() { var b = new byte[8]; BinaryPrimitives.WriteInt64BigEndian(b, Stopwatch.GetTimestamp()); return b; }

    /// <summary>A refusal from the host, with how long to wait before asking again.</summary>
    public sealed class RefusedException : Exception
    {
        public readonly int RetryMs;
        public readonly int Code;
        public RefusedException(string message, int retryMs, int code) : base(message) { RetryMs = retryMs; Code = code; }
    }

    /// <summary>Right after the upgrade, before any frame is read; the first frame written here goes out first.</summary>
    protected virtual Task OnOpened(CancellationToken ct) => Task.CompletedTask;
    /// <summary>Work that lives as long as the session (cancelled when it ends); awaited before the session closes.</summary>
    protected virtual Task Background(CancellationToken ct) => Task.CompletedTask;
    /// <summary>Any frame other than PING/PONG, on the reader task.</summary>
    protected abstract void OnFrame(byte type, byte[] body);
    /// <summary>The session ended (any reason), before <see cref="Background"/> is awaited.</summary>
    protected virtual void OnClosed() { }

    async Task Loop()
    {
        int backoff = 1000, failures = 0;
        string lastErr = null;
        var ct = _cts.Token;
        // The stream window appears before Sunshine has registered the stream; give it a moment.
        try { await Task.Delay(1000, ct); } catch (OperationCanceledException) { return; }
        while (!ct.IsCancellationRequested)
        {
            int wait;
            try
            {
                await Session(ct);
                backoff = 1000; failures = 0; lastErr = null;
                wait = backoff;
            }
            catch (RefusedException e) when (!ct.IsCancellationRequested)
            {
                failures++;
                if (e.Message != lastErr || failures % 30 == 0) Log.Info($"{e.Message} (attempt {failures})");
                lastErr = e.Message;
                wait = e.RetryMs;
            }
            catch (Exception e) when (!ct.IsCancellationRequested)
            {
                var msg = e is AggregateException a ? a.InnerException?.Message : e.Message;
                failures++;
                if (msg != lastErr || failures % 30 == 0) Log.Warn($"{Spec.Short} connect: {msg} (attempt {failures})");
                lastErr = msg;
                wait = backoff;
                backoff = Math.Min(backoff * 2, 10_000);
            }
            catch { break; }
            if (ct.IsCancellationRequested) break;
            try { await _wake.WaitAsync(wait, ct); } catch (OperationCanceledException) { break; }
        }
    }

    /// <summary>Connects to every known address of the matching hosts at once and keeps the first TCP connection.</summary>
    async Task<(TcpClient Tcp, string Host, int Port, PairedHost Paired)> Connect(CancellationToken ct)
    {
        var candidates = new List<(string Host, int Port, PairedHost Paired)>();
        if (_lastGood is { } g) candidates.Add(g);
        foreach (var h in _hosts)
            foreach (var (host, port) in h.Addresses)
                if (!candidates.Any(c => c.Host == host && c.Port == port)) candidates.Add((host, port, h));

        using var all = CancellationTokenSource.CreateLinkedTokenSource(ct);
        all.CancelAfter(5000);
        var pending = candidates.Select(async c =>
        {
            var tcp = new TcpClient(c.Host.Contains(':') ? AddressFamily.InterNetworkV6 : AddressFamily.InterNetwork) { NoDelay = true };
            try { await tcp.ConnectAsync(c.Host, c.Port, all.Token); return (tcp, c); }
            catch { tcp.Dispose(); throw; }
        }).ToList();
        Exception last = null;
        while (pending.Count > 0)
        {
            var done = await Task.WhenAny(pending);
            pending.Remove(done);
            try
            {
                var (tcp, c) = await done;
                all.Cancel();
                // Close the losers once they finish.
                foreach (var p in pending) _ = p.ContinueWith(t => { if (t.IsCompletedSuccessfully) t.Result.tcp.Dispose(); }, TaskScheduler.Default);
                return (tcp, c.Host, c.Port, c.Paired);
            }
            catch (Exception e) { last = e; }
        }
        throw new IOException("no address of the host answered" + (last != null ? $" ({last.Message})" : ""));
    }

    async Task Session(CancellationToken ct)
    {
        var (tcp, host, port, paired) = await Connect(ct);
        using var _tcp = tcp;
        var s = tcp.Client;
        s.SetSocketOption(SocketOptionLevel.Socket, SocketOptionName.KeepAlive, true);
        s.SetSocketOption(SocketOptionLevel.Tcp, SocketOptionName.TcpKeepAliveTime, 20);
        s.SetSocketOption(SocketOptionLevel.Tcp, SocketOptionName.TcpKeepAliveInterval, 5);
        s.SetSocketOption(SocketOptionLevel.Tcp, SocketOptionName.TcpKeepAliveRetryCount, 3);
        using var sessionCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        _dropNow = () => { try { sessionCts.Cancel(); } catch { } };
        using var reg = sessionCts.Token.Register(() => { try { tcp.Close(); } catch { } });
        var label = $"\"{paired.Name}\" at {host}:{port}";
        var (ssl, reader) = await Open(Spec, tcp, host, port, paired, _clientCert, label, sessionCts.Token);
        using var _ssl_ = ssl;
        _ssl = ssl;
        _lastGood = (host, port, paired);
        Label = label;
        Log.Info($"{Spec.Short}: connected to {label} ({ssl.SslProtocol}, {ssl.NegotiatedCipherSuite})");
        _out = Channel.CreateUnbounded<byte[]>(new UnboundedChannelOptions { SingleReader = true });
        _lastRx = Environment.TickCount64;
        _connected = true;
        Task writer = Task.CompletedTask, pinger = Task.CompletedTask, background = Task.CompletedTask;
        try
        {
            await OnOpened(sessionCts.Token);
            writer = Task.Run(async () =>
            {
                try
                {
                    await foreach (var f in _out.Reader.ReadAllAsync(sessionCts.Token))
                        await Write(f, sessionCts.Token);
                }
                catch (Exception e) when (!sessionCts.IsCancellationRequested) { Log.Warn($"{Spec.Short} send: " + e.Message); sessionCts.Cancel(); }
                catch { }
            });
            pinger = Task.Run(async () =>
            {
                try
                {
                    long lastPing = Environment.TickCount64;
                    while (!sessionCts.IsCancellationRequested)
                    {
                        await Task.Delay(Spec.CheckMs, sessionCts.Token);
                        long now = Environment.TickCount64;
                        if (now - _lastRx > Spec.DeadMs) { Log.Warn($"{Spec.Short}: host silent for {Spec.DeadMs / 1000} s, reconnecting"); sessionCts.Cancel(); break; }
                        if (now - lastPing >= Spec.PingMs - 100) { lastPing = now; Enqueue(Spec.PingType, PingBody()); }
                    }
                }
                catch { }
            });
            background = Background(sessionCts.Token);
            while (true)
            {
                var (t, body) = await reader.ReadFrame(Spec.MaxFrame, sessionCts.Token);
                _lastRx = Environment.TickCount64;
                if (t == Spec.PingType) Enqueue(Spec.PongType, body);
                else if (t != Spec.PongType) OnFrame(t, body);
            }
        }
        catch (Exception e) when (!ct.IsCancellationRequested)
        {
            Log.Info($"{Spec.Short}: disconnected from {label}: " + (sessionCts.IsCancellationRequested ? "link check failed or stopped" : e.Message));
        }
        finally
        {
            _connected = false;
            _out.Writer.TryComplete();
            sessionCts.Cancel();
            _dropNow = null;
            try { OnClosed(); } catch (Exception e) { Log.Error($"{Spec.Short} close: " + e); }
            try { await Task.WhenAll(writer, pinger, background); } catch { }
            _ssl = null;
        }
    }

    /// <summary>Writes one whole frame; safe from any task (frames are never interleaved).</summary>
    protected async Task Write(byte[] frame, CancellationToken ct)
    {
        var ssl = _ssl ?? throw new IOException("not connected");
        await _writeLock.WaitAsync(ct);
        try { await ssl.WriteAsync(frame, ct); }
        finally { _writeLock.Release(); }
    }

    /// <summary>Queues a frame for the writer task; dropped when not connected.</summary>
    protected void Enqueue(byte type, byte[] body)
    {
        if (!_connected) return;
        _out?.Writer.TryWrite(Frame(type, body));
    }

    public static byte[] Frame(byte type, ReadOnlySpan<byte> body)
    {
        var f = new byte[5 + body.Length];
        BinaryPrimitives.WriteUInt32BigEndian(f, (uint)(body.Length + 1));
        f[4] = type;
        body.CopyTo(f.AsSpan(5));
        return f;
    }

    /// <summary>
    /// TLS with Moonlight's client certificate and the pinned host certificate, then the upgrade request.
    /// Returns the open channel or throws <see cref="RefusedException"/> with the host's answer.
    /// </summary>
    static async Task<(SslStream, FrameReader)> Open(ChannelSpec spec, TcpClient tcp, string host, int port, PairedHost paired, X509Certificate2 clientCert, string label, CancellationToken ct)
    {
        var ssl = new SslStream(tcp.GetStream(), false);
        try
        {
            var reader = new FrameReader(ssl);
            using var c = CancellationTokenSource.CreateLinkedTokenSource(ct);
            c.CancelAfter(10_000);
            await ssl.AuthenticateAsClientAsync(new SslClientAuthenticationOptions
            {
                TargetHost = "Sunshine",
                ClientCertificates = new X509CertificateCollection { clientCert },
                LocalCertificateSelectionCallback = (_, _, _, _, _) => clientCert,
                CertificateRevocationCheckMode = X509RevocationMode.NoCheck,
                // Exactly the certificate Moonlight pinned while pairing, like Moonlight itself checks it.
                RemoteCertificateValidationCallback = (_, cert, _, _) =>
                    cert != null && CryptographicOperations.FixedTimeEquals(cert.GetRawCertData(), paired.ServerCert),
            }, c.Token);
            var request = $"GET {spec.Path} HTTP/1.1\r\nHost: {(host.Contains(':') ? "[" + host + "]" : host)}:{port}\r\n" +
                          $"Connection: Upgrade\r\nUpgrade: {spec.Upgrade}\r\nUser-Agent: SunshineClipboard/{Program.Version}\r\n\r\n";
            await ssl.WriteAsync(Encoding.ASCII.GetBytes(request), c.Token);
            var head = await reader.ReadHead(c.Token);
            var status = head.Split(' ', 3);
            int code = status.Length >= 2 && int.TryParse(status[1], out var n) ? n : 0;
            if (code != 101)
            {
                var body = await reader.ReadSome(c.Token);
                var why = body.Length > 0 && body.Length < 200 ? body.Trim() : "";
                throw code switch
                {
                    409 => new RefusedException($"{label}: {spec.Short}: waiting for the stream to start", 2000, code),
                    403 => new RefusedException($"{label}: {spec.Feature} is turned off on the host", spec.OffRetryMs, code),
                    401 => new RefusedException($"{label}: the host does not accept this client as paired", 30_000, code),
                    // Sunshine answers a client it does not trust with 200 and an XML error.
                    200 when body.Contains("401") => new RefusedException($"{label}: the host does not accept this client as paired", 30_000, 401),
                    404 or 400 or 200 => new RefusedException($"{label}: the host does not support {spec.Feature} (needs a newer Sunshine build)", spec.MissingRetryMs, code),
                    _ => new RefusedException($"{label}: {spec.Short}: refused with HTTP {code} {why}", 10_000, code),
                };
            }
            return (ssl, reader);
        }
        catch
        {
            ssl.Dispose();
            throw;
        }
    }

    /// <summary>
    /// Diagnostic: open the channel to one address, send <paramref name="first"/> if given, exchange a PING, close.
    /// Other frames from the host are ignored.
    /// </summary>
    public static async Task<Dictionary<string, object>> Probe(ChannelSpec spec, PairedHost paired, string host, int port, X509Certificate2 clientCert, byte[] first = null)
    {
        var r = new Dictionary<string, object> { ["host"] = paired.Name, ["address"] = $"{host}:{port}" };
        var sw = Stopwatch.StartNew();
        using var tcp = new TcpClient(host.Contains(':') ? AddressFamily.InterNetworkV6 : AddressFamily.InterNetwork) { NoDelay = true };
        using var cts = new CancellationTokenSource(15_000);
        try
        {
            await tcp.ConnectAsync(host, port, cts.Token);
            r["tcp_ms"] = Math.Round(sw.Elapsed.TotalMilliseconds, 1);
            var (ssl, reader) = await Open(spec, tcp, host, port, paired, clientCert, paired.Name, cts.Token);
            using var _ssl = ssl;
            r["tls"] = $"{ssl.SslProtocol} {ssl.NegotiatedCipherSuite}";
            r["result"] = "channel open (101)";
            r["open_ms"] = Math.Round(sw.Elapsed.TotalMilliseconds, 1);
            if (first != null) await ssl.WriteAsync(first, cts.Token);
            var ping = PingBody();
            var t0 = Stopwatch.GetTimestamp();
            await ssl.WriteAsync(Frame(spec.PingType, ping), cts.Token);
            while (true)
            {
                var (t, body) = await reader.ReadFrame(spec.MaxFrame, cts.Token);
                if (t == spec.PongType && body.AsSpan().SequenceEqual(ping)) break;
                if (t == spec.PingType) await ssl.WriteAsync(Frame(spec.PongType, body), cts.Token);
            }
            r["ping_ms"] = Math.Round(Stopwatch.GetElapsedTime(t0).TotalMilliseconds, 2);
        }
        catch (RefusedException e) { r["result"] = $"HTTP {e.Code}: {e.Message}"; }
        catch (Exception e) { r["result"] = "error: " + (e is AggregateException a ? a.InnerException?.Message : e.Message); }
        return r;
    }

    /// <summary>Reads the HTTP response head, then frames, from one buffered stream.</summary>
    sealed class FrameReader
    {
        readonly Stream _s;
        readonly byte[] _buf = new byte[16384];
        int _start, _end;

        public FrameReader(Stream s) => _s = s;

        async Task<bool> Fill(CancellationToken ct)
        {
            if (_start > 0 && _start == _end) { _start = _end = 0; }
            if (_end == _buf.Length)
            {
                Buffer.BlockCopy(_buf, _start, _buf, 0, _end - _start);
                _end -= _start; _start = 0;
            }
            int n = await _s.ReadAsync(_buf.AsMemory(_end), ct);
            if (n == 0) return false;
            _end += n;
            return true;
        }

        public async Task<string> ReadHead(CancellationToken ct)
        {
            while (true)
            {
                if (TakeHead() is { } head) return head;
                if (_end - _start >= 8192) throw new InvalidDataException("response head too long");
                if (!await Fill(ct)) throw new EndOfStreamException("the host closed the connection");
            }
        }

        string TakeHead()
        {
            int i = _buf.AsSpan(_start, _end - _start).IndexOf("\r\n\r\n"u8);
            if (i < 0) return null;
            var head = Encoding.ASCII.GetString(_buf, _start, i);
            _start += i + 4;
            return head;
        }

        /// <summary>Whatever body bytes are already buffered or arrive next (for error messages).</summary>
        public async Task<string> ReadSome(CancellationToken ct)
        {
            try
            {
                if (_end == _start)
                {
                    using var c = CancellationTokenSource.CreateLinkedTokenSource(ct);
                    c.CancelAfter(1000);
                    await Fill(c.Token);
                }
            }
            catch { }
            return Encoding.UTF8.GetString(_buf, _start, _end - _start);
        }

        async Task ReadExactly(Memory<byte> dst, CancellationToken ct)
        {
            int got = Math.Min(dst.Length, _end - _start);
            _buf.AsMemory(_start, got).CopyTo(dst);
            _start += got;
            if (got < dst.Length) await _s.ReadExactlyAsync(dst[got..], ct);
        }

        public async Task<(byte, byte[])> ReadFrame(long limit, CancellationToken ct)
        {
            var h = new byte[5];
            await ReadExactly(h, ct);
            long len = BinaryPrimitives.ReadUInt32BigEndian(h);
            if (len < 1 || len > limit) throw new InvalidDataException($"frame of {len} bytes exceeds limit");
            var body = new byte[len - 1];
            if (body.Length > 0) await ReadExactly(body, ct);
            return (h[4], body);
        }
    }
}
