using System.Text;

namespace SunshineClipboard;

/// <summary>clipboard.log in the data directory; rotated once to clipboard.log.1 at 1 MB. Never logs clipboard content.</summary>
static class Log
{
    static readonly object Lock = new();
    static string _path;

    public static void Open(string dir) => _path = Path.Combine(dir, "clipboard.log");
    public static void OpenFile(string path) => _path = Path.GetFullPath(path);

    public static void Info(string m) => Write("I", m);
    public static void Warn(string m) => Write("W", m);
    public static void Error(string m) => Write("E", m);

    static void Write(string level, string m)
    {
        if (_path == null) return;
        var line = $"{DateTime.Now:yyyy-MM-dd HH:mm:ss.fff} {level} {m}\r\n";
        lock (Lock)
        {
            try
            {
                var fi = new FileInfo(_path);
                if (fi.Exists && fi.Length > 1 << 20) File.Move(_path, _path + ".1", true);
                File.AppendAllText(_path, line, Encoding.UTF8);
            }
            catch { /* logging must never take the process down */ }
        }
    }

    public static string Bytes(long n) =>
        n < 1024 ? $"{n} B" : n < 1 << 20 ? $"{n / 1024.0:0.0} KB" : $"{n / 1048576.0:0.0} MB";
}
