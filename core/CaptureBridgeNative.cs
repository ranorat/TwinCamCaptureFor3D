using System;
using System.Runtime.InteropServices;

namespace TwinCamCaptureFor3D;

internal static class CaptureBridgeNative
{
    private const string DllName = "CaptureBridge.dll";

    internal const int CB_FMT_UNKNOWN = 0;

    [StructLayout(LayoutKind.Sequential, Pack = 8)]
    internal struct CbFormatInfo
    {
        public int index;
        public int width;
        public int height;
        public double fps;
        public int pixelFormat;
        public uint subtypeFourcc;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 8)]
    internal struct CbStreamInfo
    {
        public int isRunning;
        public int width;
        public int height;
        public int stride;
        public double fps;
        public int pixelFormat;
        public uint subtypeFourcc;
        public ulong frameCount;
        public long lastTimestamp;
        public int latestRawBytes;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 8)]
    internal struct CbStartOptions
    {
        public int deviceIndex;
        public int width;
        public int height;
        public double targetFps;
        public int preferredFormat;
        public uint preferredFourcc;
        public int retryCount;
        public int retryDelayMs;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 8)]
    internal struct CbAudioFormatInfo
    {
        public int sampleRate;
        public int channels;
        public int bitsPerSample;
    }

    internal enum CbControlKind : int
    {
        ProcAmp = 0,
        Camera = 1
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct CbCameraControlSpec
    {
        public int Kind;
        public int PropertyId;
        public int Supported;
        public int AutoSupported;
        public int IsAuto;
        public int MinVal;
        public int MaxVal;
        public int StepVal;
        public int DefaultVal;
        public int CurrentVal;
    }

    internal enum CbEncoderKind : int
    {
        Auto = 0,
        Qsv = 1,
        Nvenc = 2,
        Amf = 3,
        Software = 4
    }

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_device_count();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
    internal static extern int cb_get_device_name(int deviceIndex, char[] outName, int maxChars);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_format_count(int deviceIndex);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_formats(int deviceIndex, [Out] CbFormatInfo[] outFormats, int maxCount);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_start_capture_ex(ref CbStartOptions options);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void cb_stop_capture();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_stream_info(out CbStreamInfo outInfo);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_copy_latest_bgra_frame(
        byte[] dstBuffer,
        int dstCapacity,
        out int outWidth,
        out int outHeight,
        out int outBytesCopied);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_start_capture_slot(int slotIndex, ref CbStartOptions options);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void cb_stop_capture_slot(int slotIndex);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_stream_info_slot(int slotIndex, out CbStreamInfo outInfo);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_copy_latest_bgra_frame_slot(
        int slotIndex,
        byte[] dstBuffer,
        int dstCapacity,
        out int outWidth,
        out int outHeight,
        out int outBytesCopied);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_stats(
        out ulong outFrameCount,
        out long outLastTimestamp,
        out int outWidth,
        out int outHeight);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_ring_stats(
        out ulong outPushCount,
        out ulong outPopCount,
        out ulong outDroppedOnPush,
        out int outQueuedCount);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_audio_device_count();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
    internal static extern int cb_get_audio_device_name(int audioDeviceIndex, char[] outName, int maxChars);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_find_paired_audio_device(int videoDeviceIndex);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_audio_format_count(int audioDeviceIndex);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_audio_formats(
        int audioDeviceIndex,
        [Out] CbAudioFormatInfo[] outFormats,
        int maxCount);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_camera_controls(
        int deviceIndex,
        [Out] CbCameraControlSpec[] outSpecs,
        int maxCount);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_set_camera_control(
        int deviceIndex,
        int kind,
        int propertyId,
        int value,
        int isAuto);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern uint cb_get_available_encoders();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern IntPtr cb_mf_encoder_create();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_set_engine(IntPtr handle, int engineKind);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_set_audio_device(IntPtr handle, int audioDeviceIndex);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_set_audio_format(
        IntPtr handle,
        int sampleRate,
        int channels,
        int bitsPerSample);

    // CaptureBridge.dll 側に未実装のため無効化（必要になったら C++ 側と合わせて有効化）
    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_set_audio_bitrate(IntPtr handle, int bitsPerSecond);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
    internal static extern int cb_mf_encoder_start(
        IntPtr handle,
        string outputPath,
        int width,
        int height,
        int fpsNum,
        int fpsDen,
        int fixedQuality,
        int preferHardware);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_write_bgra(
        IntPtr handle,
        byte[] bgraData,
        int width,
        int height,
        long ptsHundredNs,
        long durationHundredNs);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_write_latest_frame(
        IntPtr handle,
        long ptsHundredNs,
        long durationHundredNs);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_write_queued_frame(
        IntPtr handle,
        long ptsHundredNs,
        long durationHundredNs,
        out int outHadQueuedFrame);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_write_queued_frame_ex(
        IntPtr handle,
        long ptsHundredNs,
        long durationHundredNs,
        [MarshalAs(UnmanagedType.I4)] out int outHadQueuedFrame,
        out ulong outSourceFrameCount,
        out long outSourceTimestamp);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_stop(IntPtr handle);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern void cb_mf_encoder_destroy(IntPtr handle);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl, CharSet = CharSet.Unicode)]
    internal static extern int cb_mf_encoder_get_name(IntPtr handle, char[] buf, int cchBuf);


    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_ring_stats_slot(
        int slotIndex,
        out ulong outPushCount,
        out ulong outPopCount,
        out ulong outDroppedOnPush,
        out int outQueuedCount);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_get_slot_video_config(
        int slotIndex,
        out int width,
        out int height,
        out int fpsNum,
        out int fpsDen,
        out int isBgra);

/*
[DllImport("CaptureBridge.dll", CallingConvention = CallingConvention.Cdecl)]
public static extern int cb_get_slot_video_config(
    int slotIndex,
    out int width,
    out int height,
    out int fpsNum,
    out int fpsDen);
*/

/*
[DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_write_queued_frame_slot(
        IntPtr encoderHandle,
        int slotIndex,
        long ptsHundredNs,
        long durationHundredNs,
        out int outWrote);
*/

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_write_queued_frame_slot(
        IntPtr encoderHandle,
        int slotIndex,
        long ptsHundredNs,
        long durationHundredNs,
        [MarshalAs(UnmanagedType.I4)] out int outHadQueuedFrame,
        out ulong outSourceFrameCount,
        out long outSourceTimestampHundredNs);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_reset_clock(IntPtr handle, int slotIndex);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    internal static extern int cb_mf_encoder_prestart_audio_slot(IntPtr handle, int slotIndex);

}
