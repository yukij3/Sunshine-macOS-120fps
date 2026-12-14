using System.Collections.Concurrent;
using System.Diagnostics;
using System.Net.NetworkInformation;
using System.Runtime;
using System.Security.Cryptography.X509Certificates;
using static SunshineClipboard.Native;

namespace SunshineClipboard;

/// <summary>Message-only window + clipboard listener. Everything here runs on the main (UI) thread.</summary>
sealed class Daemon
{
    const uint WM_RUN = WM_APP + 1;
    static readonly UIntPtr TimerCheck = (UIntPtr)1, TimerSettle = (UIntPtr)2;

    readonly string _dir, _cfgPath;
    readonly ConcurrentQueue<Action> _queue = new();
    readonly WndProc _proc;   // kept alive: the window holds a native pointer to it
    readonly StreamWatch _watch = new();
    IntPtr _hwnd;
    Config _cfg;
    DateTime _cfgTime;
    Client _client;
    MicLink _mic;
    IReadOnlyList<PairedHost> _hosts;
    StreamWatch.Stream _stream;
    X509Certificate2 _identity;
    string _identityPem = "";
    bool _listening, _settlePending;
    uint _lastSeen, _ownWrite, _syncedSeq;
    byte[] _lastHash = Array.Empty<byte>();
    ulong _nextId = (ulong)Random.Shared.NextInt64(1, 1L << 40);
    long _detected;

    public Daemon(string dir)
    {
        _dir = dir;
        _cfgPath = Path.Combine(dir, "config.json");
        _proc = WndProcImpl;
    }

    public void Run(EventWaitHandle stop)
    {
        _cfg = Config.Load(_cfgPath);
        _cfgTime = File.Exists(_cfgPath) ? File.GetLastWriteTimeUtc(_cfgPath) : default;
        _hwnd = CreateMessageWindow("SunshineClipboardWindow", _proc);
        RegisterSuspendResumeNotification(_hwnd, 0 /* DEVICE_NOTIFY_WINDOW_HANDLE */);
        NetworkChange.NetworkAddressChanged += (_, _) => Post(() => { _client?.Kick(); _mic?.Kick(); });
        ThreadPool.RegisterWaitForSingleObject(stop, (_, _) => Post(() => { Log.Info("stop requested"); PostQuitMessage(0); }), null, -1, true);
        Log.Info($"Sunshine clipboard companion {Program.Version} start, pid {Environment.ProcessId}; syncs while a Moonlight stream is open" +
                 (_cfg.MicEnabled ? ", offers the microphone" : ""));
        SetTimer(_hwnd, TimerCheck, 2000, IntPtr.Zero);
        Check();
        while (GetMessageW(out var msg, IntPtr.Zero, 0, 0) > 0)
        {
            TranslateMessage(ref msg);
            DispatchMessageW(ref msg);
        }
        if (_client != null) Stop("exiting", 2000);
    }

    public void Post(Action a)
    {
        _queue.Enqueue(a);
        PostMessageW(_hwnd, WM_RUN, IntPtr.Zero, IntPtr.Zero);
    }

    IntPtr WndProcImpl(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp)
    {
        try
        {
            switch (msg)
            {
                case WM_RUN:
                    while (_queue.TryDequeue(out var a)) a();
                    return IntPtr.Zero;
                case WM_TIMER when (nuint)wp == TimerCheck:
                    Check();
                    return IntPtr.Zero;
                case WM_TIMER when (nuint)wp == TimerSettle:
                    KillTimer(_hwnd, TimerSettle);
                    _settlePending = false;
                    Capture();
                    return IntPtr.Zero;
                case WM_CLIPBOARDUPDATE:
                    OnClipboardUpdate();
                    return IntPtr.Zero;
                case WM_POWERBROADCAST when (uint)wp is PBT_APMRESUMEAUTOMATIC or PBT_APMRESUMESUSPEND:
                    Log.Info("resumed from sleep");
                    _client?.Kick();
                    _mic?.Kick();
                    return (IntPtr)1;
            }
        }
        catch (Exception e) { Log.Error("handler: " + e); }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    /// <summary>Every 2 s: reload the optional config; start or stop syncing as Moonlight's stream window comes and goes.</summary>
    void Check()
    {
        try
        {
            var t = File.Exists(_cfgPath) ? File.GetLastWriteTimeUtc(_cfgPath) : default;
            if (t != _cfgTime)
            {
                _cfgTime = t;
                _cfg = Config.Load(_cfgPath);
                Log.Info("config reloaded");
                if (_client != null) SyncMic();
            }
        }
        catch (Exception e) { Log.Warn("config reload failed, keeping the old one: " + e.Message); }

        var stream = _watch.Find();
        if (stream != null && _client != null && (stream.HostName != _stream?.HostName || stream.Pid != _stream?.Pid))
            Stop("Moonlight switched streams");
        if (stream != null && _client == null) StartFor(stream);
        else if (stream == null && _client != null) Stop("Moonlight stream closed: sync off");
    }

    void StartFor(StreamWatch.Stream stream)
    {
        _stream = stream;
        MoonlightIdentity id;
        try { id = MoonlightIdentity.Load(stream.MoonlightDir); }
        catch (Exception e) { Log.Warn("cannot read Moonlight's settings: " + e.Message); return; }
        if (id.CertPem.Length == 0 || id.KeyPem.Length == 0) { Log.Warn($"no Moonlight client certificate in {id.Source}; pair Moonlight with the host first"); return; }
        if (id.CertPem != _identityPem)
        {
            try
            {
                using var pem = X509Certificate2.CreateFromPem(id.CertPem, id.KeyPem);
                // SChannel cannot use an ephemeral key for client authentication; give it a (temporary) key container.
                var cert = new X509Certificate2(pem.Export(X509ContentType.Pkcs12));
                _identity?.Dispose();
                _identity = cert;
                _identityPem = id.CertPem;
            }
            catch (Exception e) { Log.Warn("cannot load Moonlight's client certificate: " + e.Message); return; }
        }
        var matching = id.Hosts.Where(h => string.Equals(h.Name, stream.HostName, StringComparison.OrdinalIgnoreCase)).ToList();
        if (matching.Count == 0)
        {
            matching = id.Hosts;
            if (matching.Count == 0) { Log.Warn($"Moonlight has no paired hosts in {id.Source}"); return; }
            Log.Info($"no paired host is named \"{stream.HostName}\"; trying all {matching.Count} paired hosts");
        }
        Log.Info($"Moonlight is streaming from \"{stream.HostName}\": sync on");
        _client = new Client(_cfg, this, matching, _identity);
        _client.Start();
        _hosts = matching;
        SyncMic();
    }

    /// <summary>The microphone channel runs alongside the clipboard one unless config turns it off.</summary>
    void SyncMic(int waitMs = 0)
    {
        bool want = _client != null && _cfg.MicEnabled;
        if (want && _mic == null)
        {
            _mic = new MicLink(() => _cfg, _hosts, _identity, Program.MicToneHz);
            _mic.Start();
        }
        else if (!want && _mic != null)
        {
            if (_client != null) Log.Info("mic: turned off in config");
            _mic.Stop(waitMs);
            _mic = null;
        }
    }

    void Stop(string why, int waitMs = 0)
    {
        Log.Info(why);
        _client.Stop();
        _client = null;
        SyncMic(waitMs);   // closes the microphone
        _stream = null;
        Listen(false);
        Trim();
    }

    void Listen(bool on)
    {
        if (on == _listening) return;
        _listening = on;
        if (on) AddClipboardFormatListener(_hwnd); else RemoveClipboardFormatListener(_hwnd);
    }

    public void OnConnected(Client c)
    {
        if (c != _client) return;
        _lastSeen = GetClipboardSequenceNumber();
        Listen(true);
        // A copy made on the PC while disconnected (e.g. just before starting the stream) is the newest one.
        if (_cfg.PushOnConnect && _lastSeen != _syncedSeq) { _detected = Stopwatch.GetTimestamp(); Capture(); }
    }

    public void OnDisconnected(Client c)
    {
        if (_client != null && c != _client) return;
        Listen(false);
        _settlePending = false;
        KillTimer(_hwnd, TimerSettle);
    }

    void OnClipboardUpdate()
    {
        uint seq = GetClipboardSequenceNumber();
        if (seq == _ownWrite || seq == _lastSeen) return;
        _lastSeen = seq;
        if (!_settlePending) _detected = Stopwatch.GetTimestamp();
        // Settle: apps that copy in several open/close rounds (or render lazily) finish within this window.
        _settlePending = true;
        SetTimer(_hwnd, TimerSettle, 60, IntPtr.Zero);
    }

    void Capture()
    {
        if (_client == null || !_client.Connected) return;
        uint seq = GetClipboardSequenceNumber();
        if (seq == _ownWrite) return;
        var sw = Stopwatch.StartNew();
        var clip = Board.Read(_hwnd, _cfg);
        var readMs = sw.Elapsed.TotalMilliseconds;
        _lastSeen = GetClipboardSequenceNumber();
        if (clip == null || clip.Items.Count == 0) return;
        if (clip.TotalBytes > _cfg.MaxBytes)
        {
            Log.Warn($"local copy not sent: {Log.Bytes(clip.TotalBytes)} exceeds max_bytes {Log.Bytes(_cfg.MaxBytes)} ({clip.Summary()})");
            return;
        }
        var h = clip.Hash();
        _syncedSeq = _lastSeen;
        if (h.AsSpan().SequenceEqual(_lastHash)) return;
        _lastHash = h;
        clip.Id = _nextId++;
        Log.Info($"local copy -> host: clip #{clip.Id} [{clip.Summary()}] (read {readMs:0} ms, detect->send {Stopwatch.GetElapsedTime(_detected).TotalMilliseconds:0} ms)");
        _client.SendClip(clip);
        if (clip.TotalBytes > 1 << 20) Trim();
    }

    /// <summary>Applies a clip from the host. Returns the ACK status.</summary>
    public byte Apply(Clip c)
    {
        if (_client == null) return 3;
        // A local copy that has not been sent yet is newer: keep it.
        if (_settlePending || GetClipboardSequenceNumber() != _lastSeen)
        {
            Log.Info($"host clip #{c.Id} [{c.Summary()}] not applied: local copy in progress");
            return 2;
        }
        var h = c.Hash();
        if (h.AsSpan().SequenceEqual(_lastHash)) return 1;
        if (!Board.Write(_hwnd, c)) { Log.Warn($"host clip #{c.Id} not applied: clipboard busy"); return 3; }
        _ownWrite = GetClipboardSequenceNumber();
        _lastSeen = _syncedSeq = _ownWrite;
        _lastHash = h;
        Log.Info($"host clip #{c.Id} applied [{c.Summary()}]");
        if (c.TotalBytes > 1 << 20) Trim();
        return 0;
    }

    /// <summary>Give memory back after large clips or when going idle.</summary>
    static void Trim()
    {
        GCSettings.LargeObjectHeapCompactionMode = GCLargeObjectHeapCompactionMode.CompactOnce;
        GC.Collect(2, GCCollectionMode.Aggressive, true, true);
        TrimWorkingSet();
    }
}
