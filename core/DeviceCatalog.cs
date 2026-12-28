using System;
using System.Collections.Generic;
using static TwinCamCaptureFor3D.CaptureBridgeNative;

namespace TwinCamCaptureFor3D;

internal readonly record struct DeviceItem(int Index, string Name)
{
    public override string ToString() => Name;
}

internal readonly record struct VideoFormatItem(int Width, int Height, double Fps, uint Fourcc, int PixelFormat, string Label)
{
    public override string ToString() => Label;
}

internal readonly record struct AudioFormatItem(int SampleRate, int Channels, int BitsPerSample, string Label)
{
    public override string ToString() => Label;
}

internal readonly record struct EncoderEngineItem(CbEncoderKind Kind, string Label)
{
    public override string ToString() => Label;
}

internal static class DeviceCatalog
{
    public static List<DeviceItem> GetVideoDevices()
    {
        var list = new List<DeviceItem>();
        int count = cb_get_device_count();
        for (int i = 0; i < count; i++)
        {
            list.Add(new DeviceItem(i, $"[{i}] {GetVideoDeviceName(i)}"));
        }
        return list;
    }

    public static List<DeviceItem> GetAudioDevices(bool includeNone = true)
    {
        var list = new List<DeviceItem>();
        if (includeNone)
            list.Add(new DeviceItem(-1, "(音声なし)"));

        int count = cb_get_audio_device_count();
        for (int i = 0; i < count; i++)
        {
            list.Add(new DeviceItem(i, $"[{i}] {GetAudioDeviceName(i)}"));
        }
        return list;
    }

    public static List<VideoFormatItem> GetVideoFormats(int videoDeviceIndex)
    {
        var items = new List<VideoFormatItem>();
        if (videoDeviceIndex < 0) return items;

        int fmtCount = cb_get_format_count(videoDeviceIndex);
        if (fmtCount > 0)
        {
            var raw = new CbFormatInfo[fmtCount];
            int copied = cb_get_formats(videoDeviceIndex, raw, fmtCount);
            var seen = new HashSet<string>();

            for (int i = 0; i < copied; i++)
            {
                var f = raw[i];
                string fcc = FourccToString(f.subtypeFourcc);
                string key = $"{f.width}x{f.height}@{f.fps:0.##}_{fcc}";
                if (!seen.Add(key)) continue;

                items.Add(new VideoFormatItem(
                    f.width,
                    f.height,
                    f.fps > 0 ? f.fps : 30.0,
                    f.subtypeFourcc,
                    f.pixelFormat,
                    $"{f.width}x{f.height} @ {f.fps:0.##}fps ({fcc})"));
            }
        }

        if (items.Count == 0)
        {
            items.Add(new VideoFormatItem(1920, 1080, 30.0, 0, CB_FMT_UNKNOWN, "1920x1080 @ 30fps (Default)"));
        }

        return items;
    }

    public static List<AudioFormatItem> GetAudioFormats(int audioDeviceIndex, bool includeFallbackGrid = false)
    {
        var items = new List<AudioFormatItem>();
        if (audioDeviceIndex < 0) return items;

        int fmtCount = cb_get_audio_format_count(audioDeviceIndex);
        if (fmtCount > 0)
        {
            var raw = new CbAudioFormatInfo[fmtCount];
            int copied = cb_get_audio_formats(audioDeviceIndex, raw, fmtCount);
            var seen = new HashSet<string>();

            for (int i = 0; i < copied; i++)
            {
                var f = raw[i];
                int bps = f.bitsPerSample > 0 ? f.bitsPerSample : 16;
                string chLabel = f.channels == 1 ? "1ch" : $"{f.channels}ch";
                string key = $"{f.sampleRate}_{f.channels}_{bps}";
                if (!seen.Add(key)) continue;

                items.Add(new AudioFormatItem(
                    f.sampleRate,
                    f.channels,
                    bps,
                    $"{f.sampleRate} Hz / {chLabel} / {bps}bit"));
            }
        }

        if (items.Count == 0)
        {
            if (includeFallbackGrid)
            {
                int[] rates = [48000, 44100];
                int[] channels = [2, 1];
                int[] bits = [24, 16, 8];
                foreach (int r in rates)
                foreach (int ch in channels)
                foreach (int b in bits)
                {
                    string chLabel = ch == 1 ? "1ch" : "2ch";
                    items.Add(new AudioFormatItem(r, ch, b, $"{r} Hz / {chLabel} / {b}bit"));
                }
            }
            else
            {
                items.Add(new AudioFormatItem(48000, 2, 16, "48000 Hz / 2ch / 16bit"));
            }
        }

        return items;
    }

    public static int FindPairedAudioIndex(DeviceItem selectedVideo, IReadOnlyList<DeviceItem> videoDevices, IReadOnlyList<DeviceItem> audioDevices)
    {
        int paired = cb_find_paired_audio_device(selectedVideo.Index);
        if (paired >= 0) return paired;

        string vidBase = ExtractDeviceBaseKey(selectedVideo.Name);
        if (string.IsNullOrEmpty(vidBase)) return -1;

        int vidOrdinal = 0;
        bool found = false;
        foreach (var v in videoDevices)
        {
            if (v.Index == selectedVideo.Index)
            {
                found = true;
                break;
            }
            if (ExtractDeviceBaseKey(v.Name) == vidBase)
                vidOrdinal++;
        }
        if (!found) return -1;

        var matching = new List<DeviceItem>();
        foreach (var a in audioDevices)
        {
            if (a.Index < 0) continue;
            if (ExtractDeviceBaseKey(a.Name) == vidBase)
                matching.Add(a);
        }

        if (matching.Count == 0) return -1;
        return vidOrdinal < matching.Count ? matching[vidOrdinal].Index : matching[0].Index;
    }

    public static List<EncoderEngineItem> GetAvailableEncoders()
    {
        uint mask;
        try
        {
            mask = cb_get_available_encoders();
        }
        catch (EntryPointNotFoundException)
        {
            mask = (1u << (int)CbEncoderKind.Qsv) | (1u << (int)CbEncoderKind.Software);
        }

        var list = new List<EncoderEngineItem>();
        void AddIf(CbEncoderKind kind, string label)
        {
            if ((mask & (1u << (int)kind)) != 0)
                list.Add(new EncoderEngineItem(kind, label));
        }

        AddIf(CbEncoderKind.Qsv, "Intel QSV (HW)");
        AddIf(CbEncoderKind.Nvenc, "NVIDIA NVENC (HW)");
        AddIf(CbEncoderKind.Amf, "AMD AMF (HW)");
        AddIf(CbEncoderKind.Software, "Software (CPU)");

        if (list.Count == 0)
            list.Add(new EncoderEngineItem(CbEncoderKind.Auto, "Auto"));

        return list;
    }

    public static (int Num, int Den) ToFpsFraction(double fps)
    {
        if (Math.Abs(fps - 59.94) < 0.05) return (60000, 1001);
        if (Math.Abs(fps - 29.97) < 0.05) return (30000, 1001);
        if (Math.Abs(fps - 23.976) < 0.05) return (24000, 1001);
        int rounded = Math.Max(1, (int)Math.Round(fps));
        return (rounded, 1);
    }

    public static string FourccToString(uint fcc)
    {
        if (fcc == 0) return "AUTO";
        char[] c =
        [
            (char)(fcc & 0xFF),
            (char)((fcc >> 8) & 0xFF),
            (char)((fcc >> 16) & 0xFF),
            (char)((fcc >> 24) & 0xFF)
        ];
        for (int i = 0; i < 4; i++)
        {
            if (c[i] < 32 || c[i] > 126) c[i] = '.';
        }
        return new string(c);
    }

    private static string GetVideoDeviceName(int index)
    {
        var buf = new char[260];
        int len = cb_get_device_name(index, buf, buf.Length);
        return len > 0 ? new string(buf, 0, len) : $"Video {index}";
    }

    private static string GetAudioDeviceName(int index)
    {
        var buf = new char[260];
        int len = cb_get_audio_device_name(index, buf, buf.Length);
        return len > 0 ? new string(buf, 0, len) : $"Audio {index}";
    }

    private static string ExtractDeviceBaseKey(string displayName)
    {
        string s = displayName.Trim();
        if (s.StartsWith("["))
        {
            int closeIdx = s.IndexOf(']');
            if (closeIdx >= 0 && closeIdx + 1 < s.Length)
                s = s[(closeIdx + 1)..].Trim();
        }

        int parenIdx = s.IndexOf('(');
        if (parenIdx >= 0)
            s = s[..parenIdx].Trim();

        string lower = s.ToLowerInvariant();
        foreach (string suffix in new[] { " streamcamera", " microphone", " camera", " audio", " video" })
        {
            int idx = lower.IndexOf(suffix, StringComparison.Ordinal);
            if (idx >= 0)
                lower = lower[..idx].Trim();
        }
        return lower;
    }
}