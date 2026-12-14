using System.Buffers.Binary;
using System.Diagnostics;
using System.Security.Cryptography.X509Certificates;

namespace SunshineClipboard;

/// <summary>
/// The clipboard push channel to one Sunshine host: "GET /actions/clipboard" upgraded to "sunshine-clipboard/1"
/// over <see cref="Link"/>'s pinned TLS transport. Reconnects until stopped.
/// </summary>
sealed class Client : Link
{
    public static readonly ChannelSpec Channel = new()
    {
        Path = "/actions/clipboard", Upgrade = "sunshine-clipboard/1",
        Short = "clipboard", Feature = "clipboard sharing",
        PingType = (byte)FrameType.Ping, PongType = (byte)FrameType.Pong,
        CheckMs = 15_000, PingMs = 15_000, DeadMs = 40_000,
        OffRetryMs = 30_000, MissingRetryMs = 60_000,
    };

    readonly Daemon _d;
    readonly Dictionary<ulong, long> _sentAt = new();

    public Client(Config cfg, Daemon d, IReadOnlyList<PairedHost> hosts, X509Certificate2 clientCert)
        : base(Channel with { MaxFrame = Math.Min(cfg.MaxBytes + 65536, int.MaxValue - 16) }, hosts, clientCert)
    {
        _d = d;
    }

    protected override Task OnOpened(CancellationToken ct)
    {
        _d.Post(() => _d.OnConnected(this));
        return Task.CompletedTask;
    }

    protected override void OnClosed() => _d.Post(() => _d.OnDisconnected(this));

    protected override void OnFrame(byte type, byte[] body)
    {
        switch ((FrameType)type)
        {
            case FrameType.Clip:
                Clip clip;
                try { clip = Clip.Decode(body); } catch (Exception e) { Log.Warn("bad CLIP: " + e.Message); break; }
                _d.Post(() =>
                {
                    byte status = _d.Apply(clip);
                    var a = new byte[9];
                    BinaryPrimitives.WriteUInt64BigEndian(a, clip.Id);
                    a[8] = status;
                    Enqueue((byte)FrameType.Ack, a);
                });
                break;
            case FrameType.Ack when body.Length >= 9:
                var id = BinaryPrimitives.ReadUInt64BigEndian(body);
                string rtt;
                lock (_sentAt) rtt = _sentAt.Remove(id, out var t0) ? $"{Stopwatch.GetElapsedTime(t0).TotalMilliseconds:0.0} ms" : "?";
                var what = body[8] switch { 0 => "applied", 1 => "already present", 2 => "skipped (newer copy on the host)", _ => "failed" };
                Log.Info($"clip #{id} {what} on the host, send->ack {rtt}");
                break;
        }
    }

    /// <summary>Diagnostic: open the clipboard channel to one address, exchange a PING, close. Touches no clipboard.</summary>
    public static Task<Dictionary<string, object>> Probe(PairedHost paired, string host, int port, X509Certificate2 clientCert) =>
        Link.Probe(Channel with { MaxFrame = 1 << 20 }, paired, host, port, clientCert);

    public void SendClip(Clip c)
    {
        lock (_sentAt)
        {
            if (_sentAt.Count > 64) _sentAt.Clear();
            _sentAt[c.Id] = Stopwatch.GetTimestamp();
        }
        Enqueue((byte)FrameType.Clip, c.Encode());
    }
}
