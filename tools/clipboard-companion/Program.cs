using System.Runtime.InteropServices;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using static SunshineClipboard.Native;

namespace SunshineClipboard;

static class Program
{
    public static string Version => typeof(Program).Assembly.GetName().Version?.ToString(3) ?? "?";

    /// <summary>--mic-tone &lt;hz&gt; or SUNSHINE_MIC_TONE: send a test sine instead of the microphone (0 = off).</summary>
    public static double MicToneHz { get; private set; }
    /// <summary>--mic-device &lt;name&gt;: overrides config mic.device for the diagnostics.</summary>
    static string _micDevice;

    [DllImport("user32", CharSet = CharSet.Unicode)] static extern int MessageBoxW(IntPtr hwnd, string text, string caption, uint type);

    // WinExe: no console window in any mode.
    //   SunshineClipboard.exe                     install for the current user (asks nothing, confirms with a message box)
    //   SunshineClipboard.exe --install [--quiet] install or update; --quiet shows nothing (for scripts and SSH)
    //   SunshineClipboard.exe --uninstall [--quiet]
    //   SunshineClipboard.exe --run               the background sync (started by the logon task)
    //   SunshineClipboard.exe --hosts <out.json>  write what was found in Moonlight's settings (no secrets)
    //   SunshineClipboard.exe --probe <out.json> [host:port]   open the channel to each paired host and ping it
    //   SunshineClipboard.exe --dump <out.json> | --set-text <file> | --set-html <file> | --set-image <png>   clipboard diagnostics
    //   SunshineClipboard.exe --mic-probe <out.json> [--mic-device <name>]   record 2 s, write device and levels
    //   SunshineClipboard.exe --mic-run <out.log> [host:port] [seconds]      run only the microphone channel, log to a file
    //   --mic-tone <hz> (with --run or --mic-run): send a -12 dBFS sine instead of the microphone
    // Clipboard diagnostics must run in the user's desktop session (e.g. a one-shot scheduled task), not over SSH.
    [STAThread]
    static int Main(string[] args)
    {
        bool quiet = args.Contains("--quiet");
        // Options with a value, anywhere on the command line; what is left are the mode and its arguments.
        var rest = new List<string>();
        for (int i = 0; i < args.Length; i++)
        {
            if (args[i] == "--quiet") continue;
            if (args[i] is "--mic-tone" or "--mic-device" && i + 1 < args.Length)
            {
                if (args[i] == "--mic-tone") MicToneHz = ParseHz(args[++i]);
                else _micDevice = args[++i];
                continue;
            }
            rest.Add(args[i]);
        }
        if (MicToneHz == 0 && Environment.GetEnvironmentVariable("SUNSHINE_MIC_TONE") is { Length: > 0 } env) MicToneHz = ParseHz(env);
        args = rest.ToArray();
        var mode = args.FirstOrDefault() ?? "--install-interactive";
        try
        {
            switch (mode)
            {
                case "--run": return Run();
                case "--install" or "--install-interactive":
                    {
                        var message = Installer.Install();
                        if (!quiet && mode == "--install-interactive")
                            MessageBoxW(IntPtr.Zero, message, "Sunshine clipboard companion", 0x40 /* MB_ICONINFORMATION */);
                        Console.Out.WriteLine(message);
                        return 0;
                    }
                case "--uninstall":
                    {
                        var message = Installer.Uninstall();
                        if (!quiet) MessageBoxW(IntPtr.Zero, message, "Sunshine clipboard companion", 0x40);
                        Console.Out.WriteLine(message);
                        return 0;
                    }
                case "--hosts" when args.Length >= 2: return Hosts(args[1]);
                case "--probe" when args.Length >= 2: return Probe(args[1], args.Length >= 3 ? args[2] : null);
                case "--mic-probe" when args.Length >= 2: return MicProbe(args[1]);
                case "--mic-run" when args.Length >= 2: return MicRun(args[1], args.Length >= 3 && args[2].Contains(':') ? args[2] : null,
                                                                      args.Length >= 3 && int.TryParse(args[^1], out var secs) ? secs : 30);
                case "--dump" when args.Length >= 2: return Dump(args[1]);
                case "--set-text" when args.Length >= 2: return SetText(args[1]);
                case "--set-image" when args.Length >= 2: return SetImage(args[1]);
                case "--set-html" when args.Length >= 2: return SetHtml(args[1]);
                case "--version": Console.Out.WriteLine(Version); return 0;
                default: return 2;
            }
        }
        catch (Exception e)
        {
            if (mode is "--install" or "--install-interactive" or "--uninstall" && !quiet)
                MessageBoxW(IntPtr.Zero, e.Message, "Sunshine clipboard companion", 0x10 /* MB_ICONERROR */);
            if (args.Length >= 2 && mode is "--hosts" or "--probe" or "--dump" or "--set-text" or "--set-image" or "--set-html" or "--mic-probe" or "--mic-run")
                File.WriteAllText(args[1] + ".err", e.ToString());
            Console.Error.WriteLine(e.Message);
            return 1;
        }
    }

    static double ParseHz(string s) =>
        double.TryParse(s, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out var hz) ? Math.Clamp(hz, 0, 20_000) : 0;

    static int Run()
    {
        using var mutex = new Mutex(true, @"Local\SunshineClipboard.daemon", out bool first);
        if (!first) return 0;
        Directory.CreateDirectory(Installer.DataDir);
        Log.Open(Installer.DataDir);
        using var stop = new EventWaitHandle(false, EventResetMode.ManualReset, @"Local\SunshineClipboard.stop");
        try
        {
            new Daemon(Installer.DataDir).Run(stop);
            return 0;
        }
        catch (Exception e)
        {
            Log.Error("fatal: " + e);
            return 1;
        }
    }

    static int Hosts(string outPath)
    {
        var id = MoonlightIdentity.Load(PortableDir());
        var o = new Dictionary<string, object>
        {
            ["source"] = id.Source,
            ["client_certificate"] = id.CertPem.Contains("BEGIN CERTIFICATE"),
            ["client_key"] = id.KeyPem.Contains("PRIVATE KEY"),
            ["paired_hosts"] = id.Hosts.Select(h => new Dictionary<string, object>
            {
                ["name"] = h.Name,
                ["addresses"] = h.Addresses.Select(a => $"{a.Host}:{a.Port}").ToArray(),
                ["server_cert_bytes"] = h.ServerCert?.Length ?? 0,
            }).ToArray(),
        };
        File.WriteAllText(outPath, JsonSerializer.Serialize(o, new JsonSerializerOptions { WriteIndented = true }), new UTF8Encoding(false));
        return 0;

        // A portable Moonlight keeps its settings next to Moonlight.exe; its folder can be given in MOONLIGHT_DIR.
        static string PortableDir() => Environment.GetEnvironmentVariable("MOONLIGHT_DIR") ?? "";
    }

    /// <summary>
    /// Opens the clipboard channel to every paired host (or to one address given as host:port, checked against each
    /// paired host's pinned certificate), exchanges a PING and closes. Shows whether the host accepts this PC.
    /// </summary>
    static int Probe(string outPath, string address)
    {
        var id = MoonlightIdentity.Load(Environment.GetEnvironmentVariable("MOONLIGHT_DIR") ?? "");
        using var pem = X509Certificate2.CreateFromPem(id.CertPem, id.KeyPem);
        using var cert = new X509Certificate2(pem.Export(X509ContentType.Pkcs12));
        var results = new List<Dictionary<string, object>>();
        foreach (var h in id.Hosts)
        {
            if (address != null)
            {
                int colon = address.LastIndexOf(':');
                results.Add(ProbeBoth(h, address[..colon].Trim('[', ']'), int.Parse(address[(colon + 1)..]), cert));
            }
            else
            {
                foreach (var (host, port) in h.Addresses) results.Add(ProbeBoth(h, host, port, cert));
            }
        }
        File.WriteAllText(outPath, JsonSerializer.Serialize(results, new JsonSerializerOptions { WriteIndented = true }), new UTF8Encoding(false));
        return 0;

        // The clipboard channel's answer, plus the microphone channel's as mic_result / mic_ping_ms (it never opens the microphone).
        static Dictionary<string, object> ProbeBoth(PairedHost h, string host, int port, X509Certificate2 cert)
        {
            var r = Client.Probe(h, host, port, cert).GetAwaiter().GetResult();
            var m = MicLink.Probe(h, host, port, cert).GetAwaiter().GetResult();
            r["mic_result"] = m["result"];
            if (m.TryGetValue("ping_ms", out var p)) r["mic_ping_ms"] = p;
            return r;
        }
    }

    static Config LoadConfig()
    {
        var cfg = Config.Load(Path.Combine(Installer.DataDir, "config.json"));
        if (_micDevice != null) cfg.MicDevice = _micDevice;
        return cfg;
    }

    static object Db(double v) => double.IsFinite(v) ? v : "-inf";

    /// <summary>Records 2 s from the selected microphone (config mic.device or --mic-device) and writes its name and levels.</summary>
    static int MicProbe(string outPath)
    {
        var cfg = LoadConfig();
        var o = new Dictionary<string, object>
        {
            ["devices"] = WaveIn.Devices().Select(d => d.Name).ToArray(),
            ["selected_by"] = cfg.MicDevice.Length > 0 ? $"name contains: {cfg.MicDevice}" : "Windows default recording device",
            ["privacy_blocked"] = WaveIn.PrivacyBlocked(),
        };
        var level = new Level();
        int frames = 0;
        using var mic = new WaveIn(cfg.MicDevice);
        var sw = System.Diagnostics.Stopwatch.StartNew();
        try
        {
            using var done = new ManualResetEventSlim();
            mic.Open(f => { if (Interlocked.Increment(ref frames) <= 200) level.Add(f); if (frames >= 200) done.Set(); });
            o["device"] = mic.Name;
            bool ok = done.Wait(4000);
            mic.Dispose();
            o["seconds"] = Math.Round(level.Samples / (double)Pcm.Rate, 2);
            o["frames"] = Math.Min(frames, 200);
            o["peak_dbfs"] = Db(level.PeakDb);
            o["rms_dbfs"] = Db(level.RmsDb);
            o["result"] = !ok ? (frames == 0 ? "error: the device delivered no audio" : "error: the device delivered audio too slowly")
                        : level.Silent ? "ok, but pure digital silence (muted, or blocked by privacy settings?)" : "ok";
        }
        catch (MicException e) { o["device"] = mic.Name; o["result"] = "error: " + e.Message; }
        o["elapsed_ms"] = Math.Round(sw.Elapsed.TotalMilliseconds);
        File.WriteAllText(outPath, JsonSerializer.Serialize(o, new JsonSerializerOptions { WriteIndented = true }), new UTF8Encoding(false));
        return 0;
    }

    /// <summary>
    /// Runs only the microphone channel for some seconds, to the paired hosts' addresses (or the given host:port,
    /// still checked against the first paired host's pinned certificate), logging to a file. For testing.
    /// </summary>
    static int MicRun(string logPath, string address, int seconds)
    {
        Log.OpenFile(logPath);
        var id = MoonlightIdentity.Load(Environment.GetEnvironmentVariable("MOONLIGHT_DIR") ?? "");
        using var pem = X509Certificate2.CreateFromPem(id.CertPem, id.KeyPem);
        using var cert = new X509Certificate2(pem.Export(X509ContentType.Pkcs12));
        var hosts = id.Hosts;
        if (address != null)
        {
            int colon = address.LastIndexOf(':');
            hosts = id.Hosts.Take(1).Select(h =>
            {
                var c = new PairedHost { Name = h.Name, Uuid = h.Uuid, ServerCert = h.ServerCert };
                c.Addresses.Add((address[..colon].Trim('[', ']'), int.Parse(address[(colon + 1)..])));
                return c;
            }).ToList();
        }
        if (hosts.Count == 0) throw new InvalidOperationException("Moonlight has no paired hosts");
        var cfg = LoadConfig();
        Log.Info($"mic-run for {seconds} s, device: {(cfg.MicDevice.Length > 0 ? cfg.MicDevice : "default")}");
        var link = new MicLink(() => cfg, hosts, cert, MicToneHz);
        link.Start();
        Thread.Sleep(TimeSpan.FromSeconds(seconds));
        link.Stop(3000);
        Log.Info("mic-run done");
        return 0;
    }

    static int Dump(string outPath)
    {
        var hwnd = CreateMessageWindow("SunshineClipboardTool", (h, m, w, l) => DefWindowProcW(h, m, w, l));
        var o = new Dictionary<string, object> { ["time"] = DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.fff"), ["seq"] = GetClipboardSequenceNumber() };
        if (!Board.Open(hwnd)) throw new IOException("clipboard busy");
        List<uint> fmts;
        try { fmts = Board.Formats(); }
        finally { CloseClipboard(); }
        o["formats"] = fmts.Select(Board.FormatName).ToArray();
        var clip = Board.Read(hwnd, new Config());
        if (clip != null)
        {
            if (clip.Get(Fmt.Text) is { } t) o["text"] = Encoding.UTF8.GetString(t);
            if (clip.Get(Fmt.Html) is { } h) o["html"] = Encoding.UTF8.GetString(h);
            if (clip.Get(Fmt.Rtf) is { } r) o["rtf_bytes"] = r.Length;
            if (clip.Get(Fmt.Png) is { } p)
            {
                File.WriteAllBytes(outPath + ".png", p);
                o["png_bytes"] = p.Length;
                o["image"] = Images.Size(p);
            }
            o["concealed"] = clip.Concealed;
        }
        File.WriteAllText(outPath, JsonSerializer.Serialize(o, new JsonSerializerOptions { WriteIndented = true }), new UTF8Encoding(false));
        return 0;
    }

    static int SetText(string file) => Set(file, new[] { (CF_UNICODETEXT, Unicode(File.ReadAllText(file, Encoding.UTF8))) });

    static int SetImage(string file)
    {
        var dib = Images.PngToDib(File.ReadAllBytes(file));
        return Set(file, new[] { (CF_DIB, dib) });
    }

    /// <summary>Puts the file's HTML on the clipboard (CF_HTML), with the same file's text as the plain-text form.</summary>
    static int SetHtml(string file)
    {
        var html = File.ReadAllBytes(file);
        var clip = new Clip();
        clip.Items[Fmt.Html] = html;
        clip.Items[Fmt.Text] = Encoding.UTF8.GetBytes(System.Net.WebUtility.HtmlDecode(System.Text.RegularExpressions.Regex.Replace(Encoding.UTF8.GetString(html), "<[^>]*>", "")));
        var hwnd = CreateMessageWindow("SunshineClipboardTool", (h, m, w, l) => DefWindowProcW(h, m, w, l));
        if (!Board.Write(hwnd, clip)) throw new IOException("writing the clipboard failed");
        File.WriteAllText(file + ".time", DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.fff"));
        return 0;
    }

    static byte[] Unicode(string s) { var b = Encoding.Unicode.GetBytes(s); Array.Resize(ref b, b.Length + 2); return b; }

    static int Set(string file, (uint fmt, byte[] data)[] items)
    {
        var hwnd = CreateMessageWindow("SunshineClipboardTool", (h, m, w, l) => DefWindowProcW(h, m, w, l));
        if (!Board.Open(hwnd)) throw new IOException("clipboard busy");
        try
        {
            EmptyClipboard();
            foreach (var (fmt, data) in items)
            {
                var g = GlobalAlloc(GMEM_MOVEABLE, (UIntPtr)data.Length);
                var p = GlobalLock(g);
                Marshal.Copy(data, 0, p, data.Length);
                GlobalUnlock(g);
                if (SetClipboardData(fmt, g) == IntPtr.Zero) throw new IOException("SetClipboardData failed");
            }
        }
        finally { CloseClipboard(); }
        File.WriteAllText(file + ".time", DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.fff"));
        return 0;
    }
}
