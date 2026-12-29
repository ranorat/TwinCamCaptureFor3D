#pragma once

#include <cstdint>

#if defined(_WIN32)
#if defined(CAPTUREBRIDGE_EXPORTS)
#define CB_API extern "C" __declspec(dllexport)
#else
#define CB_API extern "C" __declspec(dllimport)
#endif
#else
#define CB_API extern "C"
#endif

enum CbPixelFormat : int32_t
{
    CB_FMT_UNKNOWN = 0,
    CB_FMT_NV12    = 1, // Y plane + interleaved UV plane (12bpp)
    CB_FMT_YUY2    = 2, // Packed YUYV 4:2:2 (16bpp)
    CB_FMT_MJPG    = 3, // Motion JPEG compressed bitstream
    CB_FMT_RGB24   = 4, // 24-bit BGR/RGB
    CB_FMT_RGB32   = 5, // 32-bit BGRA/BGRX
    CB_FMT_I420    = 6, // Planar Y + U + V (12bpp, FourCC 'I420')
    CB_FMT_H264    = 7, // H.264 / AVC bitstream (FourCC 'H264' / 'h264' / 'AVC1' / 'X264' 等)
    CB_FMT_OTHER   = 99 // その他サブタイプ（subtypeFourcc を参照）
};

enum CbEncoderKind : int32_t
{
    CB_ENCODER_AUTO     = 0,
    CB_ENCODER_QSV      = 1,
    CB_ENCODER_NVENC    = 2,
    CB_ENCODER_AMF      = 3,
    CB_ENCODER_SOFTWARE = 4
};

#pragma pack(push, 8)

struct CbFormatInfo
{
    int32_t  index;
    int32_t  width;
    int32_t  height;
    double   fps;
    int32_t  pixelFormat;
    uint32_t subtypeFourcc;
};

struct CbStreamInfo
{
    int32_t  isRunning;
    int32_t  width;
    int32_t  height;
    int32_t  stride;
    double   fps;
    int32_t  pixelFormat;
    uint32_t subtypeFourcc;
    uint64_t frameCount;
    int64_t  lastTimestamp;
    int32_t  latestRawBytes;
};

struct CbStartOptions
{
    int32_t  deviceIndex;
    int32_t  width;
    int32_t  height;
    double   targetFps;
    int32_t  preferredFormat;
    uint32_t preferredFourcc;
    int32_t  retryCount;
    int32_t  retryDelayMs;
};

enum CbControlKind : int32_t
{
    CB_CTRL_PROC_AMP = 0,
    CB_CTRL_CAMERA   = 1
};

enum CbProcAmpPropId : int32_t
{
    CB_PROC_BRIGHTNESS             = 0, // VideoProcAmp_Brightness
    CB_PROC_CONTRAST               = 1, // VideoProcAmp_Contrast
    CB_PROC_HUE                    = 2, // VideoProcAmp_Hue
    CB_PROC_SATURATION             = 3, // VideoProcAmp_Saturation
    CB_PROC_SHARPNESS              = 4, // VideoProcAmp_Sharpness
    CB_PROC_GAMMA                  = 5, // VideoProcAmp_Gamma
    CB_PROC_COLOR_ENABLE           = 6, // VideoProcAmp_ColorEnable
    CB_PROC_WHITE_BALANCE          = 7, // VideoProcAmp_WhiteBalance
    CB_PROC_BACKLIGHT_COMPENSATION = 8, // VideoProcAmp_BacklightCompensation
    CB_PROC_GAIN                   = 9  // VideoProcAmp_Gain
};

enum CbCameraPropId : int32_t
{
    CB_CAM_PAN      = 0, // CameraControl_Pan
    CB_CAM_TILT     = 1, // CameraControl_Tilt
    CB_CAM_ROLL     = 2, // CameraControl_Roll
    CB_CAM_ZOOM     = 3, // CameraControl_Zoom
    CB_CAM_EXPOSURE = 4, // CameraControl_Exposure
    CB_CAM_IRIS     = 5, // CameraControl_Iris
    CB_CAM_FOCUS    = 6  // CameraControl_Focus
};

struct CbCameraControlSpec
{
    int32_t kind;          // CbControlKind
    int32_t propertyId;    // CbProcAmpPropId / CbCameraPropId
    int32_t supported;     // 1 = 有効, 0 = 未対応(グレーアウト)
    int32_t autoSupported; // 1 = Auto切替可, 0 = Auto不可
    int32_t isAuto;        // 1 = 現在Auto, 0 = 現在Manual
    int32_t minVal;
    int32_t maxVal;
    int32_t stepVal;
    int32_t defaultVal;
    int32_t currentVal;
};

struct CbAudioFormatInfo
{
    int32_t sampleRate;
    int32_t channels;
    int32_t bitsPerSample;
};

CB_API int32_t cb_get_camera_controls(
    int32_t deviceIndex,
    CbCameraControlSpec* outSpecs,
    int32_t maxCount);

CB_API int32_t cb_set_camera_control(
    int32_t deviceIndex,
    int32_t kind,
    int32_t propertyId,
    int32_t value,
    int32_t isAuto);

#pragma pack(pop)

CB_API int32_t cb_get_device_count();
CB_API int32_t cb_get_device_name(int32_t deviceIndex, wchar_t* outName, int32_t maxChars);

CB_API int32_t cb_get_format_count(int32_t deviceIndex);
CB_API int32_t cb_get_formats(int32_t deviceIndex, CbFormatInfo* outFormats, int32_t maxCount);

CB_API int32_t cb_start_capture(int32_t deviceIndex, int32_t width, int32_t height, double targetFps);
CB_API int32_t cb_start_capture_ex(const CbStartOptions* options);
CB_API int32_t cb_reconnect_capture();
CB_API void    cb_stop_capture();

CB_API int32_t cb_start_capture_slot(int32_t slotIndex, const CbStartOptions* options);
CB_API void    cb_stop_capture_slot(int32_t slotIndex);
CB_API int32_t cb_get_stream_info_slot(int32_t slotIndex, CbStreamInfo* outInfo);
CB_API int32_t cb_copy_latest_bgra_frame_slot(
    int32_t  slotIndex,
    uint8_t* dstBuffer,
    int32_t  dstCapacity,
    int32_t* outWidth,
    int32_t* outHeight,
    int32_t* outBytesCopied);

CB_API int32_t cb_get_slot_video_config(
        int32_t slotIndex,
        int32_t* width,
        int32_t* height,
        int32_t* fpsNum,
        int32_t* fpsDen,
        int32_t* isBgra);

/*
CB_API int32_t cb_mf_encoder_write_queued_frame_slot(
        void* encoderHandle,
        int32_t slotIndex,
        int64_t pts100ns,
        int64_t duration100ns,
        int32_t* outWrote);
*/

CB_API int32_t cb_mf_encoder_write_queued_frame_slot(
    void*     encoderHandle,
    int32_t   slotIndex,
    int64_t   pts100ns,
    int64_t   duration100ns,
    int32_t*  outHadQueuedFrame,
    uint64_t* outSourceFrameCount,
    int64_t*  outSourceTimestampHundredNs);

CB_API int32_t cb_get_stream_info(CbStreamInfo* outInfo);
CB_API int32_t cb_get_stats(uint64_t* outFrameCount, int64_t* outLastTimestamp, int32_t* outWidth, int32_t* outHeight);

CB_API int32_t cb_copy_latest_raw_frame(
    uint8_t* dstBuffer,
    int32_t  dstCapacity,
    int32_t* outWidth,
    int32_t* outHeight,
    int32_t* outPixelFormat,
    int32_t* outBytesCopied);

CB_API int32_t cb_copy_latest_bgra_frame(
    uint8_t* dstBuffer,
    int32_t  dstCapacity,
    int32_t* outWidth,
    int32_t* outHeight,
    int32_t* outBytesCopied);

CB_API int32_t cb_copy_latest_frame_ex(
    uint8_t*  dstBuffer,
    int32_t   dstCapacity,
    int32_t*  outWidth,
    int32_t*  outHeight,
    uint32_t* outSubtypeFourcc,
    int32_t*  outBytesCopied);

CB_API int32_t cb_copy_latest_raw_frame_ex(
    uint8_t*  dstBuffer,
    int32_t   dstCapacity,
    int32_t*  outWidth,
    int32_t*  outHeight,
    int32_t*  outPixelFormat,
    uint32_t* outSubtypeFourcc,
    int32_t*  outBytesCopied);

CB_API uint32_t cb_get_available_encoders();
CB_API void*    cb_mf_encoder_create();
CB_API int32_t  cb_mf_encoder_set_engine(void* handle, int32_t engineKind);
CB_API int32_t  cb_mf_encoder_set_audio_device(void* handle, int32_t audioDeviceIndex);

CB_API int32_t cb_mf_encoder_start(
    void* handle,
    const wchar_t* outputPath,
    int32_t width,
    int32_t height,
    int32_t fpsNum,
    int32_t fpsDen,
    int32_t fixedQuality,
    int32_t preferHardware);

CB_API int32_t cb_mf_encoder_write_bgra(
    void* handle,
    const uint8_t* bgraData,
    int32_t width,
    int32_t height,
    int64_t ptsHundredNs,
    int64_t durationHundredNs);

CB_API int32_t cb_mf_encoder_write_latest_frame(
    void*   handle,
    int64_t ptsHundredNs,
    int64_t durationHundredNs);

CB_API int32_t cb_mf_encoder_write_queued_frame(
    void*   handle,
    int64_t ptsHundredNs,
    int64_t durationHundredNs,
    int32_t* outHadQueuedFrame);

CB_API int32_t cb_mf_encoder_write_queued_frame_ex(
    void*     handle,
    int64_t   ptsHundredNs,
    int64_t   durationHundredNs,
    int32_t*  outHadQueuedFrame,
    uint64_t* outSourceFrameCount,
    int64_t*  outSourceTimestamp);

CB_API int32_t cb_mf_encoder_stop(void* handle);
CB_API void    cb_mf_encoder_destroy(void* handle);
CB_API int32_t cb_mf_encoder_get_name(void* handle, wchar_t* buf, int32_t cchBuf);

// 音声入力デバイスの数を取得
CB_API int32_t cb_get_audio_device_count();

// 音声入力デバイスの表示名（FriendlyName）を取得（戻り値: コピーした文字数、失敗時 -1）
CB_API int32_t cb_get_audio_device_name(int32_t audioDeviceIndex, wchar_t* outName, int32_t maxChars);

// 指定した映像デバイスIndexにセットで紐づく音声デバイスIndexを取得（見つからない場合は -1）
CB_API int32_t cb_find_paired_audio_device(int32_t videoDeviceIndex);

CB_API int32_t cb_get_ring_stats(
    uint64_t* outPushCount,
    uint64_t* outPopCount,
    uint64_t* outDroppedOnPush,
    int32_t*  outQueuedCount);

CB_API int32_t cb_get_audio_format_count(int32_t audioDeviceIndex);
CB_API int32_t cb_get_audio_formats(int32_t audioDeviceIndex, CbAudioFormatInfo* outFormats, int32_t maxCount);
CB_API int32_t cb_mf_encoder_set_audio_format(void* handle, int32_t sampleRate, int32_t channels, int32_t bitsPerSample);

CB_API int32_t cb_get_ring_stats_slot(
    int32_t   slotIndex,
    uint64_t* outPushCount,
    uint64_t* outPopCount,
    uint64_t* outDroppedOnPush,
    int32_t*  outQueuedCount);
CB_API int32_t cb_mf_encoder_prestart_audio_slot(void* encoderHandle, int32_t slotIndex);
