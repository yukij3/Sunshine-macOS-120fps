using System.Buffers.Binary;
using System.Security.Cryptography;

namespace SunshineClipboard;

// Push-channel frames (docs/clipboard.md; host side in src/clipboard.cpp):
//   frame = u32be length-of-(type+body) | u8 type | body
//   CLIP  = u64be id | u8 flags (bit0 concealed) | u8 count | count * (u8 format | u32be len | bytes)
//   ACK   = u64be id | u8 status (0 applied, 1 already present, 2 skipped: local change pending, 3 error)
//   PING / PONG = opaque bytes, echoed
// Types 1 and 2 are reserved.
enum FrameType : byte { Clip = 3, Ack = 4, Ping = 5, Pong = 6 }

// Microphone channel frames ("sunshine-microphone/1", same framing, own numbering; body at most 64 KB):
//   HELLO (client->host, first) = UTF-8 JSON {"rate":48000,"channels":1,"format":"s16le","frame_ms":10,"client":"<name>"}
//   START / STOP (host->client, empty) = open / close the microphone
//   AUDIO (client->host) = 10 ms of PCM s16le mono 48 kHz (960 bytes)
//   ERROR (either way) = UTF-8 text, logged
//   PING / PONG = opaque bytes, echoed
// Unknown types are skipped.
enum MicFrame : byte { Hello = 1, Start = 2, Stop = 3, Audio = 4, Error = 5, Ping = 6, Pong = 7 }
enum Fmt : byte { Text = 1, Png = 2, Html = 3, Rtf = 4 }

sealed class Clip
{
    public ulong Id;
    public bool Concealed;
    public readonly SortedList<Fmt, byte[]> Items = new();

    public long TotalBytes => Items.Values.Sum(v => (long)v.Length);
    public byte[] Get(Fmt f) => Items.TryGetValue(f, out var v) ? v : null;

    public byte[] Hash()
    {
        using var h = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
        Span<byte> hdr = stackalloc byte[5];
        foreach (var (f, d) in Items)
        {
            hdr[0] = (byte)f;
            BinaryPrimitives.WriteUInt32BigEndian(hdr[1..], (uint)d.Length);
            h.AppendData(hdr);
            h.AppendData(d);
        }
        return h.GetHashAndReset();
    }

    public string Summary() =>
        string.Join(", ", Items.Select(kv => $"{kv.Key.ToString().ToLowerInvariant()} {Log.Bytes(kv.Value.Length)}")) + (Concealed ? " [concealed]" : "");

    public byte[] Encode()
    {
        var buf = new byte[10 + Items.Sum(kv => 5 + kv.Value.Length)];
        BinaryPrimitives.WriteUInt64BigEndian(buf, Id);
        buf[8] = (byte)(Concealed ? 1 : 0);
        buf[9] = (byte)Items.Count;
        int o = 10;
        foreach (var (f, d) in Items)
        {
            buf[o] = (byte)f;
            BinaryPrimitives.WriteUInt32BigEndian(buf.AsSpan(o + 1), (uint)d.Length);
            d.CopyTo(buf, o + 5);
            o += 5 + d.Length;
        }
        return buf;
    }

    public static Clip Decode(byte[] b)
    {
        if (b.Length < 10) throw new InvalidDataException("short CLIP");
        var c = new Clip { Id = BinaryPrimitives.ReadUInt64BigEndian(b), Concealed = (b[8] & 1) != 0 };
        int n = b[9], o = 10;
        for (int i = 0; i < n; i++)
        {
            if (o + 5 > b.Length) throw new InvalidDataException("short CLIP item");
            var f = b[o];
            int len = (int)BinaryPrimitives.ReadUInt32BigEndian(b.AsSpan(o + 1));
            if (len < 0 || o + 5 + len > b.Length) throw new InvalidDataException("bad CLIP item length");
            if (Enum.IsDefined(typeof(Fmt), f)) c.Items[(Fmt)f] = b.AsSpan(o + 5, len).ToArray();
            o += 5 + len;
        }
        return c;
    }
}
