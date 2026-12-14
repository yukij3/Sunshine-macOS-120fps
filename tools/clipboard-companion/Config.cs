using System.Text.Json;

namespace SunshineClipboard;

/// <summary>
/// Optional overrides in config.json next to the log (%LOCALAPPDATA%\SunshineClipboard). Nothing is required:
/// the host, certificates and addresses all come from Moonlight's own settings. Re-read when the file changes.
/// </summary>
sealed class Config
{
    public bool PushOnConnect = true;        // send the PC clipboard on connect if it changed since the last sync
    public long MaxBytes = 32L << 20;
    public bool Text = true, Image = true, Html = true, Rtf = true;
    public bool MicEnabled = true;           // offer the PC microphone to the host (it opens it only on request)
    public string MicDevice = "";            // part of a recording device's name; empty = Windows' default device
    public double MicToneHz;                 // above 0: send a test sine at -12 dBFS instead of the microphone

    public static Config Load(string path)
    {
        var c = new Config();
        if (!File.Exists(path)) return c;
        using var doc = JsonDocument.Parse(File.ReadAllText(path), new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
        var r = doc.RootElement;
        long N(string k, long d) => r.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Number ? v.GetInt64() : d;
        bool B(JsonElement e, string k, bool d) => e.ValueKind == JsonValueKind.Object && e.TryGetProperty(k, out var v) && (v.ValueKind is JsonValueKind.True or JsonValueKind.False) ? v.GetBoolean() : d;
        c.PushOnConnect = B(r, "push_on_connect", true);
        c.MaxBytes = Math.Clamp(N("max_bytes", c.MaxBytes), 1024, 32L << 20);
        if (r.TryGetProperty("formats", out var f))
        {
            c.Text = B(f, "text", true); c.Image = B(f, "image", true); c.Html = B(f, "html", true); c.Rtf = B(f, "rtf", true);
        }
        if (r.TryGetProperty("mic", out var m) && m.ValueKind == JsonValueKind.Object)
        {
            c.MicEnabled = B(m, "enabled", true);
            if (m.TryGetProperty("device", out var d) && d.ValueKind == JsonValueKind.String) c.MicDevice = d.GetString().Trim();
            if (m.TryGetProperty("tone_hz", out var t) && t.ValueKind == JsonValueKind.Number) c.MicToneHz = Math.Clamp(t.GetDouble(), 0, 20_000);
        }
        return c;
    }
}
