using System;
using System.Diagnostics;
using System.IO;
using System.Threading;
using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using static TwinCamCaptureFor3D.CaptureBridgeNative;

namespace TwinCamCaptureFor3D;

internal sealed record RecordingStartOptions(
    string OutputPath,
    int AudioDeviceIndex,
    AudioFormatItem? AudioFormat,
    CbEncoderKind EncoderKind,
    int FixedQuality,
    int PreferHardware = 1,
    int AudioBitrateBps = 0);

internal sealed record SessionSnapshot(
    int SlotIndex,
    bool IsPreviewRunning,
    bool IsRecording,
    bool HasStreamInfo,
    CbStreamInfo StreamInfo,
    string FpsSummary,
    double EncFps,
    TimeSpan Elapsed,
    long WrittenFrames,
    long TargetFrames,
    long DupFrames,
    long SameFrames,
    ulong DeltaPush,
    ulong DeltaPop,
    ulong DeltaDrop,
    int RingQueued,
    string EncoderName,
    string? Error);

internal sealed class CaptureSession : IDisposable
{
    private const long HundredNsPerSec = 10_000_000L;

    private readonly object _sync = new();
    private byte[] _previewBgraBuffer = Array.Empty<byte>();
    private ulong _lastMeasuredFrameCount;
    private int _previewDrawCountInSec;
    private DateTime _lastFpsMeasureTime = DateTime.UtcNow;
    private string _fpsSummary = string.Empty;
    private int _previewSkipCounter;

    private IntPtr _encoderHandle = IntPtr.Zero;
    private CancellationTokenSource? _recordCts;
    private Thread? _recordThread;
    private readonly Stopwatch _recordStopwatch = new();

    private int _recWidth;
    private int _recHeight;
    private int _recFpsNum;
    private int _recFpsDen = 1;
    private string _recFpsLabel = "0fps";
    private string _encoderName = string.Empty;

    private long _writtenFrames;
    private long _targetFrames;
    private long _dupFrames;
    private long _sameFrames;
    private long _lastMeasuredWrittenFrames;
    private DateTime _lastEncFpsTime = DateTime.UtcNow;
    private double _encFps;

    private ulong _basePush;
    private ulong _basePop;
    private ulong _baseDrop;
    private string? _lastError;

    public int SlotIndex { get; }
    public WriteableBitmap? PreviewBitmap { get; private set; }
    public bool IsPreviewRunning { get; private set; }
    public bool IsRecording { get; private set; }
    public string LastOutputPath { get; private set; } = string.Empty;

    public CaptureSession(int slotIndex)
    {
        SlotIndex = slotIndex;
    }

    public int StartPreview(CbStartOptions options)
    {
        StopRecording();
        StopPreview();

        ResetPreviewMetrics();
        var opt = options;
        int hr = cb_start_capture_slot(SlotIndex, ref opt);
        if (hr == 0)
        {
            IsPreviewRunning = true;
            _lastError = null;
        }
        return hr;
    }

    public void StopPreview()
    {
        StopRecording();
        IsPreviewRunning = false;
        PreviewBitmap = null;
        cb_stop_capture_slot(SlotIndex);
    }

    public int StartRecording(RecordingStartOptions opt, out string errorMessage)
    {
        errorMessage = string.Empty;
        if (!IsPreviewRunning || IsRecording)
        {
            errorMessage = "プレビュー未開始または録画中です。";
            return -1;
        }

        if (cb_get_stream_info_slot(SlotIndex, out CbStreamInfo info) != 0 || info.width <= 0 || info.height <= 0)
        {
            errorMessage = "まだフレームが取得できていません。";
            return -1;
        }

        IntPtr enc = cb_mf_encoder_create();
        if (enc == IntPtr.Zero)
        {
            errorMessage = "エンコーダ作成失敗";
            return -1;
        }

        cb_mf_encoder_set_audio_device(enc, opt.AudioDeviceIndex);
        if (opt.AudioDeviceIndex >= 0 && opt.AudioFormat is { } af)
        {
            cb_mf_encoder_set_audio_format(enc, af.SampleRate, af.Channels, af.BitsPerSample);
            int bitrate = opt.AudioBitrateBps > 0
                ? opt.AudioBitrateBps
                : (af.Channels == 1 ? 128_000 : 192_000);
            cb_mf_encoder_set_audio_bitrate(enc, bitrate);
        }
        cb_mf_encoder_set_engine(enc, (int)opt.EncoderKind);

        int recW = info.width - (info.width % 2);
        int recH = info.height - (info.height % 2);
        double effectiveFps = info.fps > 1.0 ? info.fps : 30.0;
        (int fpsNum, int fpsDen) = DeviceCatalog.ToFpsFraction(effectiveFps);

        if (cb_get_slot_video_config(SlotIndex, out int slotW, out int slotH, out int slotNum, out int slotDen, out _) == 0
            && slotW > 0 && slotH > 0 && slotNum > 0 && slotDen > 0)
        {
            recW = slotW - (slotW % 2);
            recH = slotH - (slotH % 2);
            (fpsNum, fpsDen) = DeviceCatalog.ToFpsFraction((double)slotNum / slotDen);
            effectiveFps = (double)fpsNum / fpsDen;
        }

        if (opt.AudioDeviceIndex >= 0)
        {
            _ = cb_mf_encoder_prestart_audio_slot(enc, SlotIndex);
        }

        int hr = cb_mf_encoder_start(
            enc,
            opt.OutputPath,
            recW,
            recH,
            fpsNum,
            fpsDen,
            fixedQuality: opt.FixedQuality,
            preferHardware: opt.PreferHardware);

        if (hr != 0)
        {
            cb_mf_encoder_destroy(enc);
            errorMessage = $"録画開始失敗: hr=0x{hr:X8}";
            return hr;
        }

        char[] nameBuf = new char[128];
        int nameLen = cb_mf_encoder_get_name(enc, nameBuf, nameBuf.Length);

        lock (_sync)
        {
            _encoderHandle = enc;
            _recWidth = recW;
            _recHeight = recH;
            _recFpsNum = fpsNum;
            _recFpsDen = fpsDen;
            _recFpsLabel = $"{effectiveFps:0.##}fps";
            _encoderName = nameLen > 0 ? new string(nameBuf, 0, nameLen) : string.Empty;
        }

        LastOutputPath = opt.OutputPath;
        _lastError = null;
        Interlocked.Exchange(ref _writtenFrames, 0);
        Interlocked.Exchange(ref _targetFrames, 0);
        Interlocked.Exchange(ref _dupFrames, 0);
        Interlocked.Exchange(ref _sameFrames, 0);
        _lastMeasuredWrittenFrames = 0;
        _lastEncFpsTime = DateTime.UtcNow;
        _encFps = 0;

        cb_get_ring_stats_slot(SlotIndex, out _basePush, out _basePop, out _baseDrop, out _);

        var cts = new CancellationTokenSource();
        _recordCts = cts;
        IsRecording = true;

        _recordStopwatch.Reset();
        _recordThread = new Thread(() => RecordWorkerLoop(enc, fpsNum, fpsDen, cts.Token))
        {
            Name = $"Mp4EncodeWorker_Slot{SlotIndex}",
            IsBackground = true
        };
        _recordThread.Start();
        return 0;
    }

    public void StopRecording()
    {
        bool wasRecording = IsRecording;
        IsRecording = false;
        _recordStopwatch.Stop();

        var cts = _recordCts;
        var thread = _recordThread;
        _recordCts = null;
        _recordThread = null;

        cts?.Cancel();
        if (thread != null && thread.IsAlive)
        {
            thread.Join(TimeSpan.FromSeconds(5));
        }
        cts?.Dispose();

        lock (_sync)
        {
            if (_encoderHandle != IntPtr.Zero)
            {
                cb_mf_encoder_stop(_encoderHandle);
                cb_mf_encoder_destroy(_encoderHandle);
                _encoderHandle = IntPtr.Zero;
            }
        }

        if (wasRecording)
        {
            _encFps = 0;
        }
    }

    public bool PollPreview(bool previewOff, bool is4kRecording, out bool bitmapCreated)
    {
        bitmapCreated = false;
        if (!IsPreviewRunning) return false;

        if (previewOff)
        {
            PreviewBitmap = null;
            _previewSkipCounter = 0;
            return false;
        }

        if (is4kRecording)
        {
            _previewSkipCounter++;
            if ((_previewSkipCounter % 3) != 0)
                return false;
        }
        else
        {
            _previewSkipCounter = 0;
        }

        int copied = cb_copy_latest_bgra_frame_slot(
            SlotIndex, _previewBgraBuffer, _previewBgraBuffer.Length, out int w, out int h, out int bytesCopied);

        if (copied > _previewBgraBuffer.Length)
        {
            _previewBgraBuffer = new byte[copied];
            copied = cb_copy_latest_bgra_frame_slot(
                SlotIndex, _previewBgraBuffer, _previewBgraBuffer.Length, out w, out h, out bytesCopied);
        }

        if (copied <= 0 || bytesCopied <= 0 || w <= 0 || h <= 0)
            return false;

        if (PreviewBitmap == null || PreviewBitmap.PixelWidth != w || PreviewBitmap.PixelHeight != h)
        {
            PreviewBitmap = new WriteableBitmap(w, h, 96, 96, PixelFormats.Bgra32, null);
            bitmapCreated = true;
        }

        PreviewBitmap.WritePixels(new Int32Rect(0, 0, w, h), _previewBgraBuffer, w * 4, 0);
        _previewDrawCountInSec++;
        return true;
    }

    public SessionSnapshot UpdateAndGetSnapshot(DateTime now)
    {
        bool hasInfo = cb_get_stream_info_slot(SlotIndex, out CbStreamInfo info) == 0;

        if (hasInfo)
        {
            double elapsedSec = (now - _lastFpsMeasureTime).TotalSeconds;
            if (elapsedSec >= 1.0)
            {
                ulong deltaFrames = info.frameCount >= _lastMeasuredFrameCount
                    ? info.frameCount - _lastMeasuredFrameCount
                    : info.frameCount;
                double capFps = deltaFrames / elapsedSec;
                double prevFps = _previewDrawCountInSec / elapsedSec;
                _fpsSummary = $" | Cap:{capFps:0.0}fps Prev:{prevFps:0.0}fps";

                _lastMeasuredFrameCount = info.frameCount;
                _previewDrawCountInSec = 0;
                _lastFpsMeasureTime = now;
            }
        }

        long written = Interlocked.Read(ref _writtenFrames);
        long target = Interlocked.Read(ref _targetFrames);
        long dup = Interlocked.Read(ref _dupFrames);
        long same = Interlocked.Read(ref _sameFrames);

        if (IsRecording)
        {
            double encSec = (now - _lastEncFpsTime).TotalSeconds;
            if (encSec >= 1.0)
            {
                _encFps = (written - _lastMeasuredWrittenFrames) / encSec;
                _lastMeasuredWrittenFrames = written;
                _lastEncFpsTime = now;
            }
        }

        cb_get_ring_stats_slot(SlotIndex, out ulong push, out ulong pop, out ulong drop, out int queued);
        ulong dPush = push >= _basePush ? push - _basePush : push;
        ulong dPop = pop >= _basePop ? pop - _basePop : pop;
        ulong dDrop = drop >= _baseDrop ? drop - _baseDrop : drop;

        string encName;
        lock (_sync) { encName = _encoderName; }

        return new SessionSnapshot(
            SlotIndex,
            IsPreviewRunning,
            IsRecording,
            hasInfo,
            info,
            _fpsSummary,
            _encFps,
            _recordStopwatch.Elapsed,
            written,
            target,
            dup,
            same,
            dPush,
            dPop,
            dDrop,
            queued,
            encName,
            _lastError);
    }

    public string FormatStopSummary()
    {
        cb_get_ring_stats_slot(SlotIndex, out ulong endPush, out ulong endPop, out ulong endDrop, out int endQueued);
        ulong dPush = endPush >= _basePush ? endPush - _basePush : endPush;
        ulong dPop = endPop >= _basePop ? endPop - _basePop : endPop;
        ulong dDrop = endDrop >= _baseDrop ? endDrop - _baseDrop : endDrop;

        long w = Interlocked.Read(ref _writtenFrames);
        long t = Interlocked.Read(ref _targetFrames);
        long dup = Interlocked.Read(ref _dupFrames);
        long same = Interlocked.Read(ref _sameFrames);

        int recW, recH;
        string label;
        lock (_sync) { recW = _recWidth; recH = _recHeight; label = _recFpsLabel; }

        string dur = FormatDuration(_recordStopwatch.Elapsed);
        return _lastError == null
            ? $"S{SlotIndex}({dur}) {recW}x{recH}@{label} W:{w}/{t} dP:{dPush} dO:{dPop} dDrop:{dDrop} Q:{endQueued} Dup:{dup} Same:{same}"
            : $"S{SlotIndex}({dur}) ERR({_lastError}) W:{w}/{t} Dup:{dup} Same:{same}";
    }

    public bool TrySaveSnapshotPng(string filePath, int rotationAngle)
    {
        if (!IsPreviewRunning) return false;

        var buf = new byte[Math.Max(1, _previewBgraBuffer.Length)];
        int copied = cb_copy_latest_bgra_frame_slot(SlotIndex, buf, buf.Length, out int w, out int h, out int bytesCopied);
        if (copied > buf.Length)
        {
            buf = new byte[copied];
            copied = cb_copy_latest_bgra_frame_slot(SlotIndex, buf, buf.Length, out w, out h, out bytesCopied);
        }
        if (copied <= 0 || bytesCopied <= 0 || w <= 0 || h <= 0) return false;

        BitmapSource bitmap = BitmapSource.Create(w, h, 96, 96, PixelFormats.Bgra32, null, buf, w * 4);
        int angle = OverlayRenderer.NormalizeAngle(rotationAngle);
        if (angle != 0)
            bitmap = new TransformedBitmap(bitmap, new RotateTransform(angle));

        var encoder = new PngBitmapEncoder();
        encoder.Frames.Add(BitmapFrame.Create(bitmap));
        using var fs = new FileStream(filePath, FileMode.Create, FileAccess.Write);
        encoder.Save(fs);
        return true;
    }

    private void RecordWorkerLoop(IntPtr encHandle, int fpsNum, int fpsDen, CancellationToken token)
    {
        try
        {
            // 録画開始直後のキュー空フォールバックを抑えるための短い初フレーム待ち
            cb_get_stream_info_slot(SlotIndex, out CbStreamInfo startInfo);
            ulong baseFrameCount = startInfo.frameCount;
            var waitSw = Stopwatch.StartNew();
            while (!token.IsCancellationRequested && waitSw.ElapsedMilliseconds < 300)
            {
                cb_get_ring_stats_slot(SlotIndex, out _, out _, out _, out int queued);
                if (queued > 0) break;
                if (cb_get_stream_info_slot(SlotIndex, out CbStreamInfo curInfo) == 0 && curInfo.frameCount > baseFrameCount) break;
                Thread.Sleep(1);
            }

            long written = 0;
            long dup = 0;
            long same = 0;
            bool hasPrev = false;
            ulong prevFrameCount = 0;
            long prevTs = 0;



            // 初フレーム待ちループの直後、sw / _recordStopwatch 開始直前
            cb_mf_encoder_reset_clock(encHandle, SlotIndex);
            cb_get_ring_stats_slot(SlotIndex, out _basePush, out _basePop, out _baseDrop, out _);

            long ticksPerSec = Stopwatch.Frequency;
            var sw = Stopwatch.StartNew();
            _recordStopwatch.Restart();

            while (!token.IsCancellationRequested)
            {
                IntPtr activeEnc;
                lock (_sync) { activeEnc = _encoderHandle; }
                if (activeEnc == IntPtr.Zero || activeEnc != encHandle)
                    break;

                long target = ComputeTargetFrames(sw.ElapsedTicks, ticksPerSec, fpsNum, fpsDen);
                Interlocked.Exchange(ref _targetFrames, target);

                if (written >= target)
                {
                    Thread.Sleep(1);
                    continue;
                }

                (long pts, long dur) = ComputeFrameTiming100ns(written, fpsNum, fpsDen);
                int hr = cb_mf_encoder_write_queued_frame_slot(
                    encHandle, SlotIndex, pts, dur, out int hadQueued, out ulong srcFrameCount, out long srcTs);

                if (hr == 0)
                {
                    written++;
                    if (hadQueued == 0) dup++;
                    if (hasPrev && srcFrameCount == prevFrameCount && srcTs == prevTs) same++;
                    hasPrev = true;
                    prevFrameCount = srcFrameCount;
                    prevTs = srcTs;

                    Interlocked.Exchange(ref _writtenFrames, written);
                    Interlocked.Exchange(ref _dupFrames, dup);
                    Interlocked.Exchange(ref _sameFrames, same);
                    continue;
                }

                Thread.Sleep(1);
            }
        }
        catch (Exception ex)
        {
            _lastError = $"{ex.GetType().Name}: {ex.Message}";
            WriteCrashLog($"RecordWorkerLoop_Slot{SlotIndex}", ex);
        }
    }

    private void ResetPreviewMetrics()
    {
        PreviewBitmap = null;
        _lastMeasuredFrameCount = 0;
        _previewDrawCountInSec = 0;
        _lastFpsMeasureTime = DateTime.UtcNow;
        _fpsSummary = string.Empty;
        _previewSkipCounter = 0;
    }

    private static long ComputeTargetFrames(long elapsedTicks, long ticksPerSec, int fpsNum, int fpsDen)
    {
        if (elapsedTicks <= 0 || ticksPerSec <= 0 || fpsNum <= 0 || fpsDen <= 0) return 0;
        // 100ns を経由せず直接フレーム数へ換算して丸め誤差を削減
        double frames = ((double)elapsedTicks * fpsNum) / ((double)ticksPerSec * fpsDen);
        return frames > 0.0 ? (long)Math.Floor(frames + 1e-9) : 0L;
    }

    private static (long Pts100ns, long Dur100ns) ComputeFrameTiming100ns(long frameIndex, int fpsNum, int fpsDen)
    {
        if (frameIndex < 0) frameIndex = 0;
        long pts = (long)Math.Round((double)frameIndex * HundredNsPerSec * fpsDen / fpsNum);
        long nextPts = (long)Math.Round((double)(frameIndex + 1) * HundredNsPerSec * fpsDen / fpsNum);
        if (nextPts <= pts) nextPts = pts + Math.Max(1L, HundredNsPerSec * fpsDen / fpsNum);
        return (pts, nextPts - pts);
    }

    private static void WriteCrashLog(string tag, Exception ex)
    {
        try
        {
            string logPath = Path.Combine(AppContext.BaseDirectory, "mono_crash.log");
            string text =
                $"[{DateTime.Now:yyyy-MM-dd HH:mm:ss.fff}] {tag}{Environment.NewLine}{ex}{Environment.NewLine}----------------------------------------{Environment.NewLine}";
            File.AppendAllText(logPath, text);
        }
        catch { }
    }

    public static string FormatDuration(TimeSpan ts)
    {
        if (ts < TimeSpan.Zero) ts = TimeSpan.Zero;
        return ts.TotalHours >= 1.0
            ? $"{(int)ts.TotalHours:00}:{ts.Minutes:00}:{ts.Seconds:00}"
            : $"{ts.Minutes:00}:{ts.Seconds:00}.{ts.Milliseconds / 100}";
    }

    public void Dispose()
    {
        StopPreview();
    }
}