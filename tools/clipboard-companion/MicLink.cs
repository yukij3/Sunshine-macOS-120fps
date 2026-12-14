using System.Diagnostics;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using System.Threading.Channels;

namespace SunshineClipboard;

/// <summary>
/// The microphone channel to one Sunshine host: "GET /actions/microphone" upgraded to "sunshine-microphone/1" over
/// <see cref="Link"/>'s pinned TLS transport. Sends HELLO first; the microphone is open only between the host's
/// START and STOP and is always closed when the session ends. Audio goes out as 10 ms frames of 48 kHz mono s16le
/// through a queue that keeps at most ~200 ms (the oldest frames are dropped), so capture never waits on the network.
/// </summary>
sealed class MicLink : Link
{
    public static readonly ChannelSpec Channel = new()
    {
        Path = "/actions/microphone", Upgrade = "sunshine-microphone/1",
        Short = "mic", Feature = "microphone passthrough",
        PingType = (byte)MicFrame.Ping, PongType = (byte)MicFrame.Pong,
        CheckMs = 1000, PingMs = 5000, DeadMs = 15_000,
        OffRetryMs = 5 * 60_000, MissingRetryMs = 10 * 60_000,
        MaxFrame = 1 + 65536,
    };

    const int QueueFrames = 200 / Pcm.FrameMs;

    readonly Func<Config> _cfg;
    readonly double _toneOverride;
    readonly SemaphoreSlim _changed = new(0, int.MaxValue);
    Channel<byte[]> _audio;
    volatile bool _wanted;
    long _dropped, _sent;
    Level _level;

    /// <param name="toneHz">Above 0: send a test tone instead of the microphone (else config mic.tone_hz decides).</param>
    public MicLink(Func<Config> cfg, IReadOnlyList<PairedHost> hosts, X509Certificate2 clientCert, double toneHz)
        : base(Channel, hosts, clientCert)
    {
        _cfg = cfg; _toneOverride = toneHz;
        if (ToneHz > 0) Log.Warn($"mic: TEST TONE MODE: the host gets a {ToneHz:0.#} Hz sine, not the microphone");
    }

    double ToneHz => _toneOverride > 0 ? _toneOverride : _cfg().MicToneHz;

    public static byte[] Hello()
    {
        using var ms = new MemoryStream();
        using (var w = new Utf8JsonWriter(ms))
        {
            w.WriteStartObject();
            w.WriteNumber("rate", Pcm.Rate);
            w.WriteNumber("channels", 1);
            w.WriteString("format", "s16le");
            w.WriteNumber("frame_ms", Pcm.FrameMs);
            w.WriteString("client", Environment.MachineName);
            w.WriteEndObject();
        }
        return Frame((byte)MicFrame.Hello, ms.ToArray());
    }

    protected override async Task OnOpened(CancellationToken ct)
    {
        _wanted = false;
        _audio = System.Threading.Channels.Channel.CreateBounded<byte[]>(
            new BoundedChannelOptions(QueueFrames) { FullMode = BoundedChannelFullMode.DropOldest, SingleReader = true, SingleWriter = true },
            _ => Interlocked.Increment(ref _dropped));
        await Write(Hello(), ct);
    }

    protected override Task Background(CancellationToken ct) => Task.WhenAll(Task.Run(() => Supervise(ct)), Task.Run(() => SendAudio(ct)));

    protected override void OnFrame(byte type, byte[] body)
    {
        switch ((MicFrame)type)
        {
            case MicFrame.Start:
                _wanted = true;
                _changed.Release();
                break;
            case MicFrame.Stop:
                _wanted = false;
                _changed.Release();
                break;
            case MicFrame.Error:
                var text = Encoding.UTF8.GetString(body, 0, Math.Min(body.Length, 500)).Trim();
                Log.Warn("mic: host says: " + text);
                break;
        }
    }

    protected override void OnClosed()
    {
        _wanted = false;
        _changed.Release();
    }

    void SendError(string text) => Enqueue((byte)MicFrame.Error, Encoding.UTF8.GetBytes(text));

    /// <summary>Opens and closes the audio source to follow START/STOP; reopens a device that stopped delivering.</summary>
    async Task Supervise(CancellationToken ct)
    {
        IAudioSource src = null;
        string lastErr = null;
        long nextTry = 0, openedAt = 0;
        bool silenceChecked = false;
        try
        {
            while (!ct.IsCancellationRequested)
            {
                long now = Environment.TickCount64;
                if (_wanted && src == null && now >= nextTry)
                {
                    var cfg = _cfg();
                    double hz = ToneHz;
                    src = hz > 0 ? new Tone(hz) : new WaveIn(cfg.MicDevice);
                    try
                    {
                        Interlocked.Exchange(ref _dropped, 0);
                        _sent = 0;
                        _level = new Level();
                        while (_audio.Reader.TryRead(out _)) { }
                        src.Open(OnAudio);
                        Log.Info(hz > 0 ? $"mic on: TEST TONE MODE, sending {src.Name} instead of the microphone" : $"mic on: \"{src.Name}\"");
                        openedAt = now; silenceChecked = hz > 0; lastErr = null;
                    }
                    catch (Exception e)
                    {
                        src.Dispose(); src = null;
                        var msg = e is MicException ? e.Message : "cannot open the microphone: " + e.Message;
                        if (msg != lastErr) { Log.Warn("mic: " + msg + "; retrying while the host wants it"); SendError(msg); lastErr = msg; }
                        nextTry = now + (e is MicException { NoDevice: true } ? 5000 : 3000);
                    }
                }
                else if (!_wanted && src != null)
                {
                    Close(ref src, "host stopped it");
                    lastErr = null; nextTry = 0;
                }
                else if (src != null && src.Stalled)
                {
                    var msg = $"microphone \"{src.Name}\" stopped delivering audio (unplugged?)";
                    Log.Warn($"mic: {msg}; reopening");
                    SendError(msg);
                    Close(ref src, "device lost");
                    nextTry = now + 1000;
                }
                else if (src != null && !silenceChecked && now - openedAt > 3000)
                {
                    silenceChecked = true;
                    if (_level.Samples > 0 && _level.Silent)
                        Log.Warn($"mic: \"{src.Name}\" delivers pure digital silence" + (WaveIn.PrivacyBlocked()
                            ? ": Windows blocks microphone access for desktop apps; turn on Settings > Privacy & security > Microphone > \"Let desktop apps access your microphone\""
                            : " (muted, or another app holds it exclusively?)"));
                }
                try { await _changed.WaitAsync(500, ct); } catch (OperationCanceledException) { break; }
            }
        }
        finally
        {
            if (src != null) Close(ref src, "session ended");
        }
    }

    void Close(ref IAudioSource src, string why)
    {
        var name = src.Name;
        src.Dispose();
        src = null;
        while (_audio.Reader.TryRead(out _)) { }
        var l = _level;
        Log.Info($"mic off ({why}): \"{name}\", sent {_sent} frames, dropped {Interlocked.Read(ref _dropped)}" +
                 (l != null && l.Samples > 0 ? $", peak {l.PeakDb} dBFS, rms {l.RmsDb} dBFS" : ""));
    }

    /// <summary>On the capture thread: never blocks.</summary>
    void OnAudio(byte[] frame)
    {
        if (!_wanted) return;
        _level?.Add(frame);
        _audio.Writer.TryWrite(frame);
    }

    async Task SendAudio(CancellationToken ct)
    {
        try
        {
            await foreach (var f in _audio.Reader.ReadAllAsync(ct))
            {
                if (!_wanted) continue;
                await Write(Frame((byte)MicFrame.Audio, f), ct);
                _sent++;
            }
        }
        catch (OperationCanceledException) { }
        catch (Exception e) when (!ct.IsCancellationRequested) { Log.Warn("mic send: " + e.Message); Drop(); }
    }

    /// <summary>Diagnostic: open the microphone channel to one address, send HELLO, exchange a PING, close (the microphone stays closed).</summary>
    public static Task<Dictionary<string, object>> Probe(PairedHost paired, string host, int port, X509Certificate2 clientCert) =>
        Link.Probe(Channel, paired, host, port, clientCert, Hello());
}
