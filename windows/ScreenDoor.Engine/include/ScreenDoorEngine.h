#pragma once

#include <stdint.h>

#ifdef SCREENDOOR_ENGINE_EXPORTS
#define SD_API __declspec(dllexport)
#else
#define SD_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum SD_UpscalingMode : int32_t {
    SD_UPSCALE_OFF = 0,       // Native 1080p
    SD_UPSCALE_FSR_1440P = 1, // FSR 1.0 1440p (2560x1440)
    SD_UPSCALE_FSR_4K = 2     // FSR 1.0 4K (3840x2160)
} SD_UpscalingMode;

typedef enum SD_InterpolationMode : int32_t {
    SD_INTERP_OFF = 0,
    SD_INTERP_30_TO_60 = 1,
    SD_INTERP_60_TO_120 = 2
} SD_InterpolationMode;

typedef enum SD_RifeQuality : int32_t {
    SD_RIFE_QUALITY_FAST = 0,     // 720p (1280x768) flow/interp -> FSR upscale (ideal for AMD/Intel/120Hz)
    SD_RIFE_QUALITY_NATIVE = 1,   // Full 1080p (1920x1088) native RIFE
    SD_RIFE_QUALITY_PERF = 2      // 540p (960x576) ultra-fast for low-power iGPUs
} SD_RifeQuality;

typedef enum SD_PixelFormatPref : int32_t {
    SD_PIXFMT_AUTO = 0, // Auto (Best Uncompressed: YUY2 / NV12 before MJPEG)
    SD_PIXFMT_YUY2 = 1, // Prefer YUY2 4:2:2
    SD_PIXFMT_NV12 = 2  // Prefer NV12 4:2:0
} SD_PixelFormatPref;

typedef enum SD_ColorRange : int32_t {
    SD_RANGE_LIMITED = 0, // 16-235 (HDMI default)
    SD_RANGE_FULL = 1     // 0-255
} SD_ColorRange;

typedef enum SD_ColorMatrix : int32_t {
    SD_MATRIX_BT709 = 0, // HD / HDMI
    SD_MATRIX_BT601 = 1  // SD / Legacy
} SD_ColorMatrix;

typedef enum SD_TestPatternCadence : int32_t {
    SD_CADENCE_60FPS = 0,
    SD_CADENCE_30FPS_IN_60HZ = 1
} SD_TestPatternCadence;

typedef enum SD_UsbLinkSpeed : int32_t {
    SD_USB_SPEED_UNKNOWN = 0,
    SD_USB_SPEED_LOW = 1,        // USB 1.0 (1.5 Mbps)
    SD_USB_SPEED_FULL = 2,       // USB 1.1 (12 Mbps)
    SD_USB_SPEED_HIGH = 3,       // USB 2.0 (480 Mbps)
    SD_USB_SPEED_SUPER = 4,      // USB 3.0 (5 Gbps)
    SD_USB_SPEED_SUPER_PLUS = 5  // USB 3.1+ (10+ Gbps)
} SD_UsbLinkSpeed;

typedef struct SD_RenderSettings {
    int32_t upscalingMode;      // SD_UpscalingMode
    int32_t interpolationMode;  // SD_InterpolationMode
    int32_t rifeQuality;        // SD_RifeQuality
    int32_t colorRange;         // SD_ColorRange
    int32_t colorMatrix;        // SD_ColorMatrix
    float   sharpness;          // 0.0 .. 0.5
    int32_t displaySyncEnabled; // 1 = VSync on, 0 = off
} SD_RenderSettings;

typedef struct SD_DeviceInfo {
    wchar_t id[256];
    wchar_t name[256];
    int32_t isExternal;
    int32_t usbLinkSpeed;      // SD_UsbLinkSpeed
    int32_t usbIsBottlenecked; // 1 if USB 3.0-capable device is operating on USB 2.0 or slower
    wchar_t usbLinkLabel[64];
} SD_DeviceInfo;

typedef struct SD_GpuAdapterInfo {
    wchar_t id[64];            // Adapter LUID formatted as "<HighPart>:<LowPart>" hex
    wchar_t name[128];         // DXGI_ADAPTER_DESC1::Description
    uint64_t dedicatedVramMB;
    int32_t isHardware;
    int32_t reservedPad;
} SD_GpuAdapterInfo;

typedef struct SD_CaptureModeInfo {
    int32_t mediaTypeIndex;    // Native Media Foundation media type index
    int32_t width;
    int32_t height;
    int32_t fpsNum;
    int32_t fpsDen;
    int32_t isMjpeg;
    double  fps;
    wchar_t formatName[32];    // "YUY2", "NV12", "MJPG", "BGRA"
    wchar_t label[96];         // e.g. "1920x1080 @ 60 fps (YUY2)"
} SD_CaptureModeInfo;

typedef struct SD_TelemetrySnapshot {
    double  captureFPS;
    double  displayFPS;
    double  gpuTotalMs;
    double  interpMs;
    double  upscaleMs;
    double  captureToPresentMs;
    int32_t droppedFrames;
    int32_t inputWidth;
    int32_t inputHeight;
    int32_t outputWidth;
    int32_t outputHeight;
    int32_t duplicateDetected;
    int32_t interpolatedFrameActive;
    int32_t displayRefreshHz;
    int32_t isReceivingSignal;
    int32_t isRifeReady;
    int32_t rifeIsFp16;
    int32_t usbLinkSpeed;         // SD_UsbLinkSpeed
    int32_t usbIsBottlenecked;    // 1 if USB 3.0-capable card is throttled on USB 2.0
    int32_t activeMediaTypeIndex; // Currently active MF native index (-1 if none)
    int32_t forcedMediaTypeIndex; // User override MF index (-1 = Auto)
    int32_t captureModesVersion;  // Increments whenever available capture modes / USB speed update
    int32_t reservedPad;
    wchar_t pixelFormatName[64];
    wchar_t gpuName[128];
    wchar_t statusMessage[256];
    wchar_t rifeStatusMessage[256];
    wchar_t usbLinkLabel[64];
    int32_t recentFrameCount;
    double  recentFrameTimesMs[60];
} SD_TelemetrySnapshot;

typedef struct SD_EngineHandle_T* SD_EngineHandle;

// Lifecycle
SD_API SD_EngineHandle SD_CreateEngine(const wchar_t* appDir, const wchar_t* modelPathOverride);
SD_API void SD_DestroyEngine(SD_EngineHandle engine);

// SwapChainPanel / Window attachment (returns IDXGISwapChain3* AddRef'd for ISwapChainPanelNative::SetSwapChain)
SD_API void* SD_GetSwapChain(SD_EngineHandle engine);
SD_API void  SD_ResizeViewport(SD_EngineHandle engine, int32_t pixelWidth, int32_t pixelHeight, float scaleX, float scaleY);
SD_API void  SD_SetDisplayRefreshHz(SD_EngineHandle engine, int32_t refreshHz);

// Render settings
SD_API void SD_UpdateRenderSettings(SD_EngineHandle engine, const SD_RenderSettings* settings);

// Video capture devices & capture modes
SD_API int32_t SD_GetVideoDevices(SD_EngineHandle engine, SD_DeviceInfo* outDevices, int32_t maxCount);
SD_API void    SD_RefreshVideoDevices(SD_EngineHandle engine, int32_t autoSelectExternal);
SD_API void    SD_SelectVideoDevice(SD_EngineHandle engine, const wchar_t* deviceId, int32_t pixelFormatPref);
SD_API void    SD_GetSelectedVideoDevice(SD_EngineHandle engine, wchar_t* outDeviceId, int32_t maxChars);
SD_API int32_t SD_GetVideoModes(SD_EngineHandle engine, SD_CaptureModeInfo* outModes, int32_t maxCount);
SD_API void    SD_SelectVideoMode(SD_EngineHandle engine, int32_t mediaTypeIndex);

// GPU adapters (DirectX 12 / DirectML decode, color conversion, FSR 1.0, and RIFE)
SD_API int32_t SD_GetGpuAdapters(SD_EngineHandle engine, SD_GpuAdapterInfo* outAdapters, int32_t maxCount);
SD_API int32_t SD_SelectGpuAdapter(SD_EngineHandle engine, const wchar_t* adapterId);
SD_API void    SD_GetSelectedGpuAdapter(SD_EngineHandle engine, wchar_t* outAdapterId, int32_t maxChars);

// Audio passthrough devices
SD_API int32_t SD_GetAudioDevices(SD_EngineHandle engine, SD_DeviceInfo* outDevices, int32_t maxCount);
SD_API void    SD_RefreshAudioDevices(SD_EngineHandle engine, int32_t autoSelectExternal);
SD_API void    SD_SelectAudioDevice(SD_EngineHandle engine, const wchar_t* deviceId);
SD_API void    SD_GetSelectedAudioDevice(SD_EngineHandle engine, wchar_t* outDeviceId, int32_t maxChars);
SD_API void    SD_SetAudioGain(SD_EngineHandle engine, float volume, int32_t muted);

// Built-in 1080p motion test pattern
SD_API void SD_SetTestPattern(SD_EngineHandle engine, int32_t enabled, int32_t cadence);

// Telemetry snapshot
SD_API void SD_GetTelemetry(SD_EngineHandle engine, SD_TelemetrySnapshot* outSnapshot);

// Headless/console benchmark self-test (runs all upscaling + RIFE DirectML modes on test pattern or active UVC)
SD_API int32_t SD_RunSelfTest(SD_EngineHandle engine, int32_t useTestPattern);

#ifdef __cplusplus
}
#endif
