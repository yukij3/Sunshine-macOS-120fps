using System.Diagnostics;
using System.Runtime.InteropServices;
using Microsoft.Win32;

namespace SunshineClipboard;

/// <summary>Where the microphone channel's audio comes from: 48 kHz mono s16le, delivered in 10 ms frames.</summary>
interface IAudioSource : IDisposable
{
    string Name { get; }
    /// <summary>Starts delivering frames to the sink; throws <see cref="MicException"/> with a log-ready reason.</summary>
    void Open(Action<byte[]> sink);
    /// <summary>True when an open source has stopped delivering (device unplugged, driver error).</summary>
    bool Stalled { get; }
}

sealed class MicException : Exception
{
    public readonly bool NoDevice;
    public MicException(string message, bool noDevice = false) : base(message) { NoDevice = noDevice; }
}

static class Pcm
{
    public const int Rate = 48000, FrameMs = 10, FrameBytes = Rate / 1000 * FrameMs * 2;   // 960

    public static double Db(double linear) => linear <= 0 ? double.NegativeInfinity : 20 * Math.Log10(linear);
}

/// <summary>
/// The microphone through the classic winmm waveIn API: no dependencies, works for any desktop app, and Windows'
/// audio engine (or the wave mapper) converts whatever the device runs at to 48 kHz mono 16-bit. Buffers complete
/// on a private thread woken by a waveIn event (CALLBACK_EVENT, so no work runs inside a driver callback); the
/// sink must not block.
/// </summary>
sealed class WaveIn : IAudioSource
{
    const uint WAVE_MAPPER = 0xFFFFFFFF;
    const uint CALLBACK_EVENT = 0x00050000, WAVE_MAPPED = 0x0004;
    const uint WHDR_DONE = 0x1;
    const int MMSYSERR_NOERROR = 0, MMSYSERR_ERROR = 1, MMSYSERR_BADDEVICEID = 2, MMSYSERR_NOTENABLED = 3, MMSYSERR_ALLOCATED = 4,
              MMSYSERR_NODRIVER = 6, MMSYSERR_NOMEM = 7, WAVERR_BADFORMAT = 32, WAVERR_STILLPLAYING = 33;
    const uint DRVM_MAPPER_PREFERRED_GET = 0x2000 + 21;
    const int Buffers = 5;

    [StructLayout(LayoutKind.Sequential, Pack = 2)]
    struct WAVEFORMATEX
    {
        public ushort wFormatTag, nChannels;
        public uint nSamplesPerSec, nAvgBytesPerSec;
        public ushort nBlockAlign, wBitsPerSample, cbSize;
    }

    [StructLayout(LayoutKind.Sequential)]
    struct WAVEHDR
    {
        public IntPtr lpData;
        public uint dwBufferLength, dwBytesRecorded;
        public IntPtr dwUser;
        public uint dwFlags, dwLoops;
        public IntPtr lpNext, reserved;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct WAVEINCAPSW
    {
        public ushort wMid, wPid;
        public uint vDriverVersion;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string szPname;
        public uint dwFormats;
        public ushort wChannels, wReserved1;
    }

    [DllImport("winmm")] static extern uint waveInGetNumDevs();
    [DllImport("winmm", CharSet = CharSet.Unicode)] static extern int waveInGetDevCapsW(UIntPtr id, ref WAVEINCAPSW caps, uint size);
    [DllImport("winmm")] static extern int waveInOpen(out IntPtr hwi, uint id, ref WAVEFORMATEX fmt, IntPtr callback, IntPtr instance, uint flags);
    [DllImport("winmm")] static extern int waveInPrepareHeader(IntPtr hwi, IntPtr hdr, uint size);
    [DllImport("winmm")] static extern int waveInUnprepareHeader(IntPtr hwi, IntPtr hdr, uint size);
    [DllImport("winmm")] static extern int waveInAddBuffer(IntPtr hwi, IntPtr hdr, uint size);
    [DllImport("winmm")] static extern int waveInStart(IntPtr hwi);
    [DllImport("winmm")] static extern int waveInReset(IntPtr hwi);
    [DllImport("winmm")] static extern int waveInClose(IntPtr hwi);
    [DllImport("winmm")] static extern int waveInMessage(IntPtr hwi, uint msg, out uint p1, out uint p2);

    static readonly uint HdrSize = (uint)Marshal.SizeOf<WAVEHDR>();
    static readonly int OffBytes = (int)Marshal.OffsetOf<WAVEHDR>(nameof(WAVEHDR.dwBytesRecorded));
    static readonly int OffFlags = (int)Marshal.OffsetOf<WAVEHDR>(nameof(WAVEHDR.dwFlags));

    readonly string _want;
    IntPtr _hwi, _mem;
    readonly IntPtr[] _hdr = new IntPtr[Buffers];
    AutoResetEvent _event;
    Thread _thread;
    volatile bool _closing;
    long _lastData, _openedAt;
    volatile bool _gotData;
    volatile bool _failed;

    public string Name { get; private set; } = "";

    /// <param name="want">Part of a device name (case-insensitive), or empty for the default recording device.</param>
    public WaveIn(string want) { _want = want ?? ""; }

    public static List<(uint Id, string Name)> Devices()
    {
        var list = new List<(uint, string)>();
        uint n = waveInGetNumDevs();
        for (uint i = 0; i < n; i++)
        {
            var caps = new WAVEINCAPSW();
            if (waveInGetDevCapsW((UIntPtr)i, ref caps, (uint)Marshal.SizeOf<WAVEINCAPSW>()) == MMSYSERR_NOERROR) list.Add((i, caps.szPname ?? $"device {i}"));
        }
        return list;
    }

    /// <summary>The device the wave mapper records from: Windows' default communications/recording device.</summary>
    static string DefaultName(List<(uint Id, string Name)> devices)
    {
        if (waveInMessage(new IntPtr(-1) /* WAVE_MAPPER */, DRVM_MAPPER_PREFERRED_GET, out uint id, out _) == MMSYSERR_NOERROR)
            foreach (var d in devices) if (d.Id == id) return d.Name;
        return devices.Count > 0 ? devices[0].Name : "";
    }

    /// <summary>Picks the device: (id, name, mapped). Throws when there is none or none matches.</summary>
    (uint Id, string Name, bool Mapped) Select()
    {
        var devices = Devices();
        if (devices.Count == 0) throw new MicException("no microphone (recording device) found", noDevice: true);
        if (_want.Length == 0) return (WAVE_MAPPER, DefaultName(devices), false);
        foreach (var d in devices)
            if (d.Name.Contains(_want, StringComparison.OrdinalIgnoreCase)) return (d.Id, d.Name, true);
        throw new MicException($"no recording device matches \"{_want}\" (have: {string.Join(", ", devices.Select(d => d.Name))})", noDevice: true);
    }

    public void Open(Action<byte[]> sink)
    {
        if (_hwi != IntPtr.Zero) return;
        var (id, name, mapped) = Select();
        Name = name;
        var fmt = new WAVEFORMATEX
        {
            wFormatTag = 1 /* PCM */, nChannels = 1, nSamplesPerSec = Pcm.Rate, nAvgBytesPerSec = Pcm.Rate * 2,
            nBlockAlign = 2, wBitsPerSample = 16, cbSize = 0,
        };
        _event = new AutoResetEvent(false);
        // A specific device goes through the wave mapper too (WAVE_MAPPED), so it converts rate and channels as needed.
        int r = waveInOpen(out _hwi, id, ref fmt, _event.SafeWaitHandle.DangerousGetHandle(), IntPtr.Zero, CALLBACK_EVENT | (mapped ? WAVE_MAPPED : 0));
        if (r != MMSYSERR_NOERROR)
        {
            _hwi = IntPtr.Zero;
            _event.Dispose(); _event = null;
            throw new MicException(OpenError(r, name), noDevice: r is MMSYSERR_BADDEVICEID or MMSYSERR_NODRIVER);
        }
        try
        {
            _mem = Marshal.AllocHGlobal(Buffers * ((int)HdrSize + Pcm.FrameBytes));
            for (int i = 0; i < Buffers; i++)
            {
                var h = _mem + i * (int)HdrSize;
                var data = _mem + Buffers * (int)HdrSize + i * Pcm.FrameBytes;
                Marshal.StructureToPtr(new WAVEHDR { lpData = data, dwBufferLength = Pcm.FrameBytes }, h, false);
                Check(waveInPrepareHeader(_hwi, h, HdrSize), "waveInPrepareHeader");
                _hdr[i] = h;
                Check(waveInAddBuffer(_hwi, h, HdrSize), "waveInAddBuffer");
            }
            _closing = false; _failed = false;
            _lastData = _openedAt = Environment.TickCount64;
            _gotData = false;
            _thread = new Thread(() => Pump(sink)) { IsBackground = true, Name = "mic capture", Priority = ThreadPriority.AboveNormal };
            _thread.Start();
            Check(waveInStart(_hwi), "waveInStart");
        }
        catch
        {
            Dispose();
            throw;
        }
    }

    static void Check(int r, string what)
    {
        if (r != MMSYSERR_NOERROR) throw new MicException($"{what} failed (MMRESULT {r})");
    }

    static string OpenError(int r, string name) => r switch
    {
        MMSYSERR_BADDEVICEID or MMSYSERR_NODRIVER => $"microphone \"{name}\" is gone (MMRESULT {r})",
        WAVERR_BADFORMAT => $"microphone \"{name}\" refuses 48 kHz mono 16-bit (MMRESULT {r})",
        MMSYSERR_NOMEM => $"cannot open microphone \"{name}\": out of memory (MMRESULT {r})",
        _ when PrivacyBlocked() => $"Windows blocks microphone access for desktop apps: turn on Settings > Privacy & security > Microphone > \"Let desktop apps access your microphone\" (waveInOpen MMRESULT {r})",
        MMSYSERR_ALLOCATED or MMSYSERR_NOTENABLED or MMSYSERR_ERROR =>
            $"cannot open microphone \"{name}\" (MMRESULT {r}); if Windows blocks it, turn on Settings > Privacy & security > Microphone > \"Let desktop apps access your microphone\"",
        _ => $"cannot open microphone \"{name}\" (MMRESULT {r})",
    };

    /// <summary>Windows' microphone privacy switches (all users, this user, desktop apps), as stored by Settings.</summary>
    public static bool PrivacyBlocked()
    {
        const string key = @"Software\Microsoft\Windows\CurrentVersion\CapabilityAccessManager\ConsentStore\microphone";
        static bool Deny(RegistryKey root, string path)
        {
            try { using var k = root.OpenSubKey(path); return string.Equals(k?.GetValue("Value") as string, "Deny", StringComparison.OrdinalIgnoreCase); }
            catch { return false; }
        }
        return Deny(Registry.LocalMachine, key) || Deny(Registry.CurrentUser, key) || Deny(Registry.CurrentUser, key + @"\NonPackaged");
    }

    void Pump(Action<byte[]> sink)
    {
        int next = 0;
        while (!_closing)
        {
            _event.WaitOne(200);
            // Buffers complete in the order they were queued.
            while (!_closing)
            {
                var h = _hdr[next];
                uint flags = (uint)Marshal.ReadInt32(h, OffFlags);
                if ((flags & WHDR_DONE) == 0) break;
                int n = Marshal.ReadInt32(h, OffBytes);
                if (n > 0)
                {
                    var frame = new byte[Pcm.FrameBytes];   // a short (final) buffer is padded with silence
                    Marshal.Copy(Marshal.ReadIntPtr(h), frame, 0, Math.Min(n, Pcm.FrameBytes));
                    Interlocked.Exchange(ref _lastData, Environment.TickCount64);
                    _gotData = true;
                    try { sink(frame); } catch { }
                }
                Marshal.WriteInt32(h, OffBytes, 0);
                Marshal.WriteInt32(h, OffFlags, (int)(flags & ~WHDR_DONE));
                if (!_closing && waveInAddBuffer(_hwi, h, HdrSize) != MMSYSERR_NOERROR) { _failed = true; return; }
                next = (next + 1) % Buffers;
            }
        }
    }

    /// <summary>
    /// The device is gone or broken: the driver refused a buffer, or no buffer for over a second once audio has
    /// flowed. Before the first buffer it gets 4 s (Bluetooth hands-free switching and some USB devices start slowly).
    /// </summary>
    public bool Stalled
    {
        get
        {
            if (_hwi == IntPtr.Zero) return false;
            if (_failed) return true;
            long now = Environment.TickCount64;
            return _gotData ? now - Interlocked.Read(ref _lastData) > 1000 : now - _openedAt > 4000;
        }
    }

    /// <summary>
    /// Stops the capture thread first (so nothing re-queues a buffer), then resets and closes the device; the
    /// microphone-in-use indicator goes off at waveInClose. Memory winmm may still own is leaked rather than freed.
    /// </summary>
    public void Dispose()
    {
        _closing = true;
        if (_thread != null)
        {
            _event?.Set();
            if (!_thread.Join(3000))
            {
                Log.Error($"mic: capture thread for \"{Name}\" did not stop; leaving the device open");
                return;   // keep handle, buffers and event alive: the thread may still use them
            }
            _thread = null;
        }
        bool released = true;
        if (_hwi != IntPtr.Zero)
        {
            int r = MMSYSERR_NOERROR;
            for (int attempt = 0; attempt < 5; attempt++)
            {
                waveInReset(_hwi);   // marks every queued buffer done
                released = true;
                foreach (var h in _hdr)
                    if (h != IntPtr.Zero && waveInUnprepareHeader(_hwi, h, HdrSize) != MMSYSERR_NOERROR) released = false;
                r = waveInClose(_hwi);
                if (r != WAVERR_STILLPLAYING) break;
                Thread.Sleep(20);
            }
            if (r != MMSYSERR_NOERROR)
            {
                Log.Error($"mic: closing \"{Name}\" failed (MMRESULT {r}); leaking its buffers");
                released = false;
            }
            _hwi = IntPtr.Zero;
        }
        if (!released) { _mem = IntPtr.Zero; Array.Clear(_hdr); _event = null; return; }
        Array.Clear(_hdr);
        if (_mem != IntPtr.Zero) { Marshal.FreeHGlobal(_mem); _mem = IntPtr.Zero; }
        _event?.Dispose();
        _event = null;
    }
}

/// <summary>A sine at -12 dBFS instead of the microphone, paced by the clock: for testing the chain without a speaker.</summary>
sealed class Tone : IAudioSource
{
    [DllImport("winmm")] static extern uint timeBeginPeriod(uint ms);
    [DllImport("winmm")] static extern uint timeEndPeriod(uint ms);

    readonly double _hz;
    volatile bool _closing;
    Thread _thread;

    public Tone(double hz) { _hz = hz; }
    public string Name => $"test tone {_hz:0.#} Hz at -12 dBFS";
    public bool Stalled => false;

    public void Open(Action<byte[]> sink)
    {
        if (_thread != null) return;
        _closing = false;
        _thread = new Thread(() => Run(sink)) { IsBackground = true, Name = "mic tone", Priority = ThreadPriority.AboveNormal };
        _thread.Start();
    }

    void Run(Action<byte[]> sink)
    {
        const int samples = Pcm.FrameBytes / 2;
        double amp = Math.Pow(10, -12 / 20.0) * 32767, step = 2 * Math.PI * _hz / Pcm.Rate, phase = 0;
        timeBeginPeriod(1);
        try
        {
            var clock = Stopwatch.StartNew();
            long sent = 0;
            while (!_closing)
            {
                // Frames due by now (at most 20 at once after a stall), each exactly 10 ms of signal.
                long due = (long)(clock.Elapsed.TotalMilliseconds / Pcm.FrameMs) + 1;
                if (due - sent > 20) sent = due - 20;
                for (; sent < due && !_closing; sent++)
                {
                    var f = new byte[Pcm.FrameBytes];
                    for (int i = 0; i < samples; i++)
                    {
                        short v = (short)Math.Round(amp * Math.Sin(phase));
                        f[2 * i] = (byte)v; f[2 * i + 1] = (byte)(v >> 8);
                        phase += step;
                        if (phase > 2 * Math.PI) phase -= 2 * Math.PI;
                    }
                    try { sink(f); } catch { }
                }
                Thread.Sleep(2);
            }
        }
        finally { timeEndPeriod(1); }
    }

    public void Dispose()
    {
        _closing = true;
        _thread?.Join(1000);
        _thread = null;
    }
}

/// <summary>Peak and RMS of s16le frames.</summary>
sealed class Level
{
    long _n;
    double _sum;
    int _peak;

    public void Add(byte[] f)
    {
        for (int i = 0; i + 1 < f.Length; i += 2)
        {
            int v = (short)(f[i] | f[i + 1] << 8);
            int a = Math.Abs(v);
            if (a > _peak) _peak = a;
            _sum += (double)v * v;
        }
        _n += f.Length / 2;
    }

    public long Samples => _n;
    public bool Silent => _peak == 0;
    public double PeakDb => Math.Round(Pcm.Db(_peak / 32768.0), 1);
    public double RmsDb => _n == 0 ? double.NegativeInfinity : Math.Round(Pcm.Db(Math.Sqrt(_sum / _n) / 32768.0), 1);
}
