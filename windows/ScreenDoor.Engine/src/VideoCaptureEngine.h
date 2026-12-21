#pragma once

#include "Common.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

namespace sd {

class D3D12Renderer;

class VideoCaptureEngine {
public:
    explicit VideoCaptureEngine(D3D12Renderer* renderer);
    ~VideoCaptureEngine();

    VideoCaptureEngine(const VideoCaptureEngine&) = delete;
    VideoCaptureEngine& operator=(const VideoCaptureEngine&) = delete;

    void Start();
    void Stop();

    void RefreshDevicesAndStart(bool autoSelectExternal);
    void SelectDevice(const std::wstring& deviceId, SD_PixelFormatPref pref);
    void SelectCaptureMode(int32_t mediaTypeIndex); // -1 = Auto
    void SetPausedForTestPattern(bool paused);

    std::vector<SD_DeviceInfo> GetDevices() const;
    std::wstring GetSelectedDeviceId() const;
    std::vector<SD_CaptureModeInfo> GetAvailableModes() const;

private:
    struct NativeFormatInfo {
        uint32_t mediaTypeIndex = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        double maxFps = 0.0;
        uint32_t fpsNum = 0;
        uint32_t fpsDen = 1;
        GUID subtype = GUID_NULL;
        bool isMJPEG = false;
    };

    struct UsbLinkInfo {
        SD_UsbLinkSpeed speed = SD_USB_SPEED_UNKNOWN;
        bool isBottlenecked = false;
        std::wstring label;
    };

    void StopCaptureThread();
    void StartCaptureThread(const std::wstring& deviceId, SD_PixelFormatPref pref, int32_t forcedMediaTypeIndex);
    void CaptureLoop(std::wstring deviceId, SD_PixelFormatPref pref, int32_t forcedMediaTypeIndex);
    static bool IsLikelyExternalCapture(const std::wstring& name, const std::wstring& symLink);
    static UsbLinkInfo QueryUsbLinkSpeed(const std::wstring& symLink, const std::wstring& friendlyName);
    static bool SelectBestMediaType(
        IMFSourceReader* reader,
        SD_PixelFormatPref pref,
        int32_t forcedMediaTypeIndex,
        NativeFormatInfo& outBest,
        CaptureFrameFormat& outFrameFmt,
        std::vector<SD_CaptureModeInfo>& outModes,
        bool& outUsedForcedMode);

    D3D12Renderer* m_renderer = nullptr;
    bool m_mfStarted = false;

    mutable std::mutex m_stateMutex;
    std::vector<SD_DeviceInfo> m_devices;
    std::vector<SD_CaptureModeInfo> m_availableModes;
    std::wstring m_selectedDeviceId;
    SD_PixelFormatPref m_pixelPref = SD_PIXFMT_AUTO;
    int32_t m_forcedMediaTypeIndex = -1;
    int32_t m_activeMediaTypeIndex = -1;
    int32_t m_modesVersion = 0;
    bool m_pausedForTestPattern = false;

    std::atomic<bool> m_running{false};
    std::thread m_captureThread;
};

} // namespace sd
