#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <usbioctl.h>

#include "VideoCaptureEngine.h"
#include "D3D12Renderer.h"
#include <cwctype>
#include <cstdlib>

namespace sd {

namespace {

// GUID_DEVINTERFACE_USB_HUB
const GUID kUsbHubInterfaceGuid = {
    0xf18a0e88, 0xc30c, 0x11d0, { 0x88, 0x15, 0x00, 0xa0, 0xc9, 0x06, 0xbe, 0xd8 }
};

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

bool ParseHexField(const std::wstring& lowerStr, const wchar_t* prefix, uint16_t& outVal) {
    size_t pos = lowerStr.find(prefix);
    if (pos == std::wstring::npos) return false;
    pos += wcslen(prefix);
    if (pos + 4 > lowerStr.size()) return false;
    wchar_t hexBuf[5] = { lowerStr[pos], lowerStr[pos + 1], lowerStr[pos + 2], lowerStr[pos + 3], L'\0' };
    wchar_t* endPtr = nullptr;
    unsigned long v = wcstoul(hexBuf, &endPtr, 16);
    if (endPtr != hexBuf + 4) return false;
    outVal = static_cast<uint16_t>(v);
    return true;
}

std::wstring UsbSpeedToLabel(SD_UsbLinkSpeed speed) {
    switch (speed) {
    case SD_USB_SPEED_LOW:        return L"USB 1.0 (1.5 Mbps)";
    case SD_USB_SPEED_FULL:       return L"USB 1.1 (12 Mbps)";
    case SD_USB_SPEED_HIGH:       return L"USB 2.0 (480 Mbps)";
    case SD_USB_SPEED_SUPER:      return L"USB 3.0 (5 Gbps)";
    case SD_USB_SPEED_SUPER_PLUS: return L"USB 3.1+ (10 Gbps)";
    default:                      return L"";
    }
}

int FormatSortRank(const wchar_t* fmt) {
    if (_wcsicmp(fmt, L"YUY2") == 0) return 0;
    if (_wcsicmp(fmt, L"NV12") == 0) return 1;
    if (_wcsicmp(fmt, L"BGRA") == 0) return 2;
    return 3; // MJPG
}

int ResolutionSortRank(int32_t w, int32_t h) {
    if (w == 1920 && h == 1080) return 0;
    if (w == 1280 && h == 720)  return 1;
    if (w == 2560 && h == 1440) return 2;
    if (w == 3840 && h == 2160) return 3;
    return 4;
}

std::wstring FormatFpsText(double fps) {
    wchar_t buf[32]{};
    double rounded = std::round(fps);
    if (std::fabs(fps - rounded) < 0.05) {
        swprintf_s(buf, L"%d", static_cast<int>(rounded));
    } else {
        swprintf_s(buf, L"%.2f", fps);
    }
    return buf;
}

} // namespace

VideoCaptureEngine::VideoCaptureEngine(D3D12Renderer* renderer)
    : m_renderer(renderer) {}

VideoCaptureEngine::~VideoCaptureEngine() {
    Stop();
}

void VideoCaptureEngine::Start() {
    if (!m_mfStarted) {
        if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
            m_mfStarted = true;
        }
    }
    RefreshDevicesAndStart(true);
}

void VideoCaptureEngine::Stop() {
    StopCaptureThread();
    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
}

bool VideoCaptureEngine::IsLikelyExternalCapture(const std::wstring& name, const std::wstring& symLink) {
    std::wstring combined = ToLower(name + L" " + symLink);
    // Prioritize USB HDMI capture cards (MacroSilicon, Elgato, AVerMedia, Genki, ShadowCast, UVC HDMI)
    if (combined.find(L"hdmi") != std::wstring::npos ||
        combined.find(L"capture") != std::wstring::npos ||
        combined.find(L"usb3.0 video") != std::wstring::npos ||
        combined.find(L"usb video") != std::wstring::npos ||
        combined.find(L"macrosilicon") != std::wstring::npos ||
        combined.find(L"cam link") != std::wstring::npos ||
        combined.find(L"elgato") != std::wstring::npos ||
        combined.find(L"avermedia") != std::wstring::npos ||
        combined.find(L"shadowcast") != std::wstring::npos ||
        combined.find(L"genki") != std::wstring::npos) {
        return true;
    }
    // Exclude obvious built-in laptop webcams if identifiable
    if (combined.find(L"integrated") != std::wstring::npos ||
        combined.find(L"front") != std::wstring::npos ||
        combined.find(L"ir camera") != std::wstring::npos) {
        return false;
    }
    return combined.find(L"usb") != std::wstring::npos;
}

VideoCaptureEngine::UsbLinkInfo VideoCaptureEngine::QueryUsbLinkSpeed(
    const std::wstring& symLink,
    const std::wstring& friendlyName)
{
    UsbLinkInfo result{};
    std::wstring lowerLink = ToLower(symLink);
    uint16_t targetVid = 0, targetPid = 0;
    if (!ParseHexField(lowerLink, L"vid_", targetVid) || !ParseHexField(lowerLink, L"pid_", targetPid)) {
        return result;
    }

    HDEVINFO devs = SetupDiGetClassDevsW(
        &kUsbHubInterfaceGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devs == INVALID_HANDLE_VALUE) {
        return result;
    }

    bool likelyExtCapture = IsLikelyExternalCapture(friendlyName, symLink);
    std::wstring lowerName = ToLower(friendlyName);
    bool nameClaimsUsb3 = (lowerName.find(L"usb3") != std::wstring::npos || lowerName.find(L"3.0") != std::wstring::npos);

    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(ifData);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devs, nullptr, &kUsbHubInterfaceGuid, i, &ifData); ++i) {
        DWORD reqSize = 0;
        SetupDiGetDeviceInterfaceDetailW(devs, &ifData, nullptr, 0, &reqSize, nullptr);
        if (reqSize == 0) continue;

        std::vector<BYTE> detailBuf(reqSize);
        auto* detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(detailBuf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (!SetupDiGetDeviceInterfaceDetailW(devs, &ifData, detail, reqSize, nullptr, nullptr)) {
            continue;
        }

        HANDLE hHub = CreateFileW(detail->DevicePath, GENERIC_WRITE, FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (hHub == INVALID_HANDLE_VALUE) continue;

        USB_NODE_INFORMATION nodeInfo{};
        DWORD bytes = 0;
        if (DeviceIoControl(hHub, IOCTL_USB_GET_NODE_INFORMATION, &nodeInfo, sizeof(nodeInfo),
                            &nodeInfo, sizeof(nodeInfo), &bytes, nullptr)) {
            const UCHAR numPorts = nodeInfo.u.HubInformation.HubDescriptor.bNumberOfPorts;
            std::vector<BYTE> connBuf(4096);

            for (ULONG p = 1; p <= numPorts; ++p) {
                memset(connBuf.data(), 0, connBuf.size());
                auto& conn = *reinterpret_cast<USB_NODE_CONNECTION_INFORMATION_EX*>(connBuf.data());
                conn.ConnectionIndex = p;

                if (!DeviceIoControl(hHub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
                                     connBuf.data(), static_cast<DWORD>(connBuf.size()),
                                     connBuf.data(), static_cast<DWORD>(connBuf.size()),
                                     &bytes, nullptr)) {
                    continue;
                }

                if (conn.ConnectionStatus != DeviceConnected) continue;
                if (conn.DeviceDescriptor.idVendor != targetVid || conn.DeviceDescriptor.idProduct != targetPid) continue;

                // Query V2 connection info: on Windows USBHUB3, EX::Speed clamps SuperSpeed devices to UsbHighSpeed (2),
                // so EX_V2::Flags.DeviceIsOperatingAtSuperSpeedOrHigher is required to detect USB 3.0/3.1+ accurately!
                USB_NODE_CONNECTION_INFORMATION_EX_V2 v2{};
                v2.ConnectionIndex = p;
                v2.Length = sizeof(v2);
                v2.SupportedUsbProtocols.Usb110 = 1;
                v2.SupportedUsbProtocols.Usb200 = 1;
                v2.SupportedUsbProtocols.Usb300 = 1;
                DWORD v2Bytes = 0;
                bool hasV2 = DeviceIoControl(
                    hHub, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX_V2,
                    &v2, sizeof(v2), &v2, sizeof(v2), &v2Bytes, nullptr) != FALSE;

                SD_UsbLinkSpeed speed = SD_USB_SPEED_UNKNOWN;
                if (hasV2 && v2.Flags.DeviceIsOperatingAtSuperSpeedPlusOrHigher) {
                    speed = SD_USB_SPEED_SUPER_PLUS;
                } else if ((hasV2 && v2.Flags.DeviceIsOperatingAtSuperSpeedOrHigher)
                           || conn.Speed == UsbSuperSpeed
                           || conn.DeviceDescriptor.bcdUSB >= 0x0300) {
                    speed = SD_USB_SPEED_SUPER;
                } else {
                    switch (conn.Speed) {
                    case UsbLowSpeed:  speed = SD_USB_SPEED_LOW; break;
                    case UsbFullSpeed: speed = SD_USB_SPEED_FULL; break;
                    case UsbHighSpeed: speed = SD_USB_SPEED_HIGH; break;
                    default: break;
                    }
                }

                bool superCapable = (hasV2 && v2.Flags.DeviceIsSuperSpeedCapableOrHigher)
                    || (conn.DeviceDescriptor.bcdUSB >= 0x0210)
                    || nameClaimsUsb3
                    || likelyExtCapture;
                bool bottlenecked = (speed >= SD_USB_SPEED_LOW && speed <= SD_USB_SPEED_HIGH && superCapable);

                if (static_cast<int>(speed) > static_cast<int>(result.speed)) {
                    result.speed = speed;
                    result.isBottlenecked = bottlenecked;
                    result.label = UsbSpeedToLabel(speed);
                }
            }
        }
        CloseHandle(hHub);
    }

    SetupDiDestroyDeviceInfoList(devs);
    return result;
}

void VideoCaptureEngine::RefreshDevicesAndStart(bool autoSelectExternal) {
    std::vector<SD_DeviceInfo> found;

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1)) &&
        SUCCEEDED(attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attrs.Get(), &devices, &count))) {
            for (UINT32 i = 0; i < count; ++i) {
                WCHAR* namePtr = nullptr;
                UINT32 nameLen = 0;
                WCHAR* linkPtr = nullptr;
                UINT32 linkLen = 0;

                std::wstring name = L"USB Video Device";
                std::wstring symLink;
                if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &namePtr, &nameLen))) {
                    name = namePtr;
                    CoTaskMemFree(namePtr);
                }
                if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &linkPtr, &linkLen))) {
                    symLink = linkPtr;
                    CoTaskMemFree(linkPtr);
                }

                if (!symLink.empty()) {
                    SD_DeviceInfo info{};
                    CopyWideString(info.id, 256, symLink);
                    CopyWideString(info.name, 256, name);
                    info.isExternal = IsLikelyExternalCapture(name, symLink) ? 1 : 0;
                    auto linkInfo = QueryUsbLinkSpeed(symLink, name);
                    info.usbLinkSpeed = static_cast<int32_t>(linkInfo.speed);
                    info.usbIsBottlenecked = linkInfo.isBottlenecked ? 1 : 0;
                    CopyWideString(info.usbLinkLabel, 64, linkInfo.label);
                    found.push_back(info);
                }
                devices[i]->Release();
            }
            CoTaskMemFree(devices);
        }
    }

    std::sort(found.begin(), found.end(), [](const SD_DeviceInfo& a, const SD_DeviceInfo& b) {
        if (a.isExternal != b.isExternal) return a.isExternal > b.isExternal;
        return _wcsicmp(a.name, b.name) < 0;
    });

    std::wstring chosenId;
    SD_PixelFormatPref pref = SD_PIXFMT_AUTO;
    int32_t forcedIdx = -1;
    bool paused = false;

    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        std::wstring prevId = m_selectedDeviceId;
        m_devices = found;

        bool currentExists = false;
        bool currentIsExt = false;
        for (const auto& d : found) {
            if (m_selectedDeviceId == d.id) {
                currentExists = true;
                currentIsExt = (d.isExternal != 0);
                break;
            }
        }

        if (!currentExists || (autoSelectExternal && m_selectedDeviceId.empty())) {
            m_selectedDeviceId.clear();
            for (const auto& d : found) {
                if (d.isExternal) { m_selectedDeviceId = d.id; break; }
            }
            if (m_selectedDeviceId.empty() && !found.empty()) {
                m_selectedDeviceId = found.front().id;
            }
        } else if (autoSelectExternal && !currentIsExt) {
            for (const auto& d : found) {
                if (d.isExternal) { m_selectedDeviceId = d.id; break; }
            }
        }

        if (m_selectedDeviceId != prevId) {
            m_forcedMediaTypeIndex = -1;
            m_activeMediaTypeIndex = -1;
        }

        chosenId = m_selectedDeviceId;
        pref = m_pixelPref;
        forcedIdx = m_forcedMediaTypeIndex;
        paused = m_pausedForTestPattern;
    }

    if (chosenId.empty()) {
        StopCaptureThread();
        int32_t ver = 0;
        {
            std::lock_guard<std::mutex> lk(m_stateMutex);
            m_availableModes.clear();
            m_activeMediaTypeIndex = -1;
            m_forcedMediaTypeIndex = -1;
            ver = ++m_modesVersion;
        }
        if (m_renderer) {
            m_renderer->SetCaptureLinkAndModesInfo(SD_USB_SPEED_UNKNOWN, false, L"", -1, -1, ver);
            m_renderer->SetCaptureStatus(
                L"No USB capture card detected. Plug in your HDMI capture card or press T for Test Pattern.",
                false);
        }
        return;
    }

    if (!paused) {
        StartCaptureThread(chosenId, pref, forcedIdx);
    }
}

void VideoCaptureEngine::SelectDevice(const std::wstring& deviceId, SD_PixelFormatPref pref) {
    bool paused = false;
    std::wstring activeId;
    int32_t forcedIdx = -1;
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        bool changedDevice = (!deviceId.empty() && deviceId != m_selectedDeviceId);
        bool changedPref = (pref != m_pixelPref);
        if (!deviceId.empty()) {
            m_selectedDeviceId = deviceId;
        }
        m_pixelPref = pref;
        // Switching capture device or pixel format preference returns mode selection to Auto
        if (changedDevice || changedPref) {
            m_forcedMediaTypeIndex = -1;
        }
        activeId = m_selectedDeviceId;
        forcedIdx = m_forcedMediaTypeIndex;
        paused = m_pausedForTestPattern;
    }

    if (!paused && !activeId.empty()) {
        StartCaptureThread(activeId, pref, forcedIdx);
    }
}

void VideoCaptureEngine::SelectCaptureMode(int32_t mediaTypeIndex) {
    bool paused = false;
    std::wstring activeId;
    SD_PixelFormatPref pref = SD_PIXFMT_AUTO;
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        m_forcedMediaTypeIndex = (mediaTypeIndex >= 0) ? mediaTypeIndex : -1;
        activeId = m_selectedDeviceId;
        pref = m_pixelPref;
        paused = m_pausedForTestPattern;
    }

    if (!paused && !activeId.empty()) {
        StartCaptureThread(activeId, pref, (mediaTypeIndex >= 0) ? mediaTypeIndex : -1);
    }
}

void VideoCaptureEngine::SetPausedForTestPattern(bool paused) {
    std::wstring chosenId;
    SD_PixelFormatPref pref = SD_PIXFMT_AUTO;
    int32_t forcedIdx = -1;
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        m_pausedForTestPattern = paused;
        chosenId = m_selectedDeviceId;
        pref = m_pixelPref;
        forcedIdx = m_forcedMediaTypeIndex;
    }

    if (paused) {
        StopCaptureThread();
    } else if (!chosenId.empty()) {
        StartCaptureThread(chosenId, pref, forcedIdx);
    }
}

std::vector<SD_DeviceInfo> VideoCaptureEngine::GetDevices() const {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    return m_devices;
}

std::wstring VideoCaptureEngine::GetSelectedDeviceId() const {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    return m_selectedDeviceId;
}

std::vector<SD_CaptureModeInfo> VideoCaptureEngine::GetAvailableModes() const {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    return m_availableModes;
}

void VideoCaptureEngine::StopCaptureThread() {
    m_running.store(false);
    if (m_captureThread.joinable()) {
        m_captureThread.join();
    }
}

void VideoCaptureEngine::StartCaptureThread(const std::wstring& deviceId, SD_PixelFormatPref pref, int32_t forcedMediaTypeIndex) {
    StopCaptureThread();
    m_running.store(true);
    m_captureThread = std::thread(&VideoCaptureEngine::CaptureLoop, this, deviceId, pref, forcedMediaTypeIndex);
}

bool VideoCaptureEngine::SelectBestMediaType(
    IMFSourceReader* reader,
    SD_PixelFormatPref pref,
    int32_t forcedMediaTypeIndex,
    NativeFormatInfo& outBest,
    CaptureFrameFormat& outFrameFmt,
    std::vector<SD_CaptureModeInfo>& outModes,
    bool& outUsedForcedMode)
{
    outModes.clear();
    outUsedForcedMode = false;

    int bestScore = INT_MIN;
    bool foundAny = false;
    bool foundForced = false;
    NativeFormatInfo forcedInfo{};

    for (DWORD idx = 0;; ++idx) {
        ComPtr<IMFMediaType> mt;
        HRESULT hr = reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, idx, &mt);
        if (hr == MF_E_NO_MORE_TYPES || FAILED(hr)) break;

        GUID subtype = GUID_NULL;
        UINT32 w = 0, h = 0;
        UINT32 fpsNum = 0, fpsDen = 1;
        UINT32 maxFpsNum = 0, maxFpsDen = 1;
        mt->GetGUID(MF_MT_SUBTYPE, &subtype);
        MFGetAttributeSize(mt.Get(), MF_MT_FRAME_SIZE, &w, &h);
        MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE, &fpsNum, &fpsDen);

        if (w == 0 || h == 0) continue;
        double fps = (fpsDen > 0) ? (static_cast<double>(fpsNum) / static_cast<double>(fpsDen)) : 30.0;
        UINT32 chosenFpsNum = fpsNum;
        UINT32 chosenFpsDen = fpsDen;
        if (SUCCEEDED(MFGetAttributeRatio(mt.Get(), MF_MT_FRAME_RATE_RANGE_MAX, &maxFpsNum, &maxFpsDen)) && maxFpsDen > 0) {
            double maxRangeFps = static_cast<double>(maxFpsNum) / static_cast<double>(maxFpsDen);
            if (maxRangeFps > fps + 0.1) {
                fps = maxRangeFps;
                chosenFpsNum = maxFpsNum;
                chosenFpsDen = maxFpsDen;
            }
        }

        bool isYUY2  = (subtype == MFVideoFormat_YUY2);
        bool isNV12  = (subtype == MFVideoFormat_NV12);
        bool isRGB32 = (subtype == MFVideoFormat_RGB32 || subtype == MFVideoFormat_ARGB32);
        bool isMJPG  = (subtype == MFVideoFormat_MJPG);

        if (!isYUY2 && !isNV12 && !isRGB32 && !isMJPG) continue;

        const wchar_t* fmtName = isYUY2 ? L"YUY2" : (isNV12 ? L"NV12" : (isMJPG ? L"MJPG" : L"BGRA"));

        // Collect deduplicated list of hardware-supported modes for the UI
        int32_t fpsKey = static_cast<int32_t>(std::round(fps * 10.0));
        bool dup = false;
        for (const auto& existing : outModes) {
            if (existing.width == static_cast<int32_t>(w) &&
                existing.height == static_cast<int32_t>(h) &&
                static_cast<int32_t>(std::round(existing.fps * 10.0)) == fpsKey &&
                _wcsicmp(existing.formatName, fmtName) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            SD_CaptureModeInfo mode{};
            mode.mediaTypeIndex = static_cast<int32_t>(idx);
            mode.width = static_cast<int32_t>(w);
            mode.height = static_cast<int32_t>(h);
            mode.fpsNum = static_cast<int32_t>(chosenFpsNum);
            mode.fpsDen = static_cast<int32_t>(chosenFpsDen);
            mode.isMjpeg = isMJPG ? 1 : 0;
            mode.fps = fps;
            CopyWideString(mode.formatName, 32, fmtName);
            std::wstring label = std::to_wstring(w) + L"\u00D7" + std::to_wstring(h)
                + L" @ " + FormatFpsText(fps) + L" fps (" + fmtName + L")";
            CopyWideString(mode.label, 96, label);
            outModes.push_back(mode);
        }

        if (forcedMediaTypeIndex >= 0 && static_cast<DWORD>(forcedMediaTypeIndex) == idx) {
            forcedInfo.mediaTypeIndex = idx;
            forcedInfo.width = w;
            forcedInfo.height = h;
            forcedInfo.maxFps = fps;
            forcedInfo.fpsNum = chosenFpsNum;
            forcedInfo.fpsDen = chosenFpsDen;
            forcedInfo.subtype = subtype;
            forcedInfo.isMJPEG = isMJPG;
            foundForced = true;
        }

        int score = 0;
        // Resolution scoring: strong preference for 1080p (consoles), then 720p
        if (w == 1920 && h == 1080) score += 100000;
        else if (w == 1280 && h == 720) score += 50000;
        else if (w <= 1920 && h <= 1080) score += static_cast<int>((w * h) / 100);
        else score += 10000;

        // Frame rate scoring: strong preference for 60fps
        if (fps >= 59.5) score += 50000;
        else score += static_cast<int>(fps * 500.0);

        // Pixel format preference: always prefer uncompressed over MJPEG for lowest latency & clean HDMI blacks
        switch (pref) {
        case SD_PIXFMT_AUTO:
            if (!isMJPG) score += 25000;
            if (isYUY2) score += 10000;
            else if (isNV12) score += 9000;
            else if (isRGB32) score += 8000;
            break;
        case SD_PIXFMT_YUY2:
            if (!isMJPG) score += 15000;
            if (isYUY2) score += 12000;
            else if (isNV12) score += 6000;
            else if (isRGB32) score += 5000;
            break;
        case SD_PIXFMT_NV12:
            if (isNV12) score += 17000;
            else if (isYUY2) score += 6000;
            else if (isRGB32) score += 5000;
            else if (isMJPG) score += 8000; // MJPEG decodes to NV12
            break;
        }

        if (score > bestScore) {
            bestScore = score;
            outBest.mediaTypeIndex = idx;
            outBest.width = w;
            outBest.height = h;
            outBest.maxFps = fps;
            outBest.fpsNum = chosenFpsNum;
            outBest.fpsDen = chosenFpsDen;
            outBest.subtype = subtype;
            outBest.isMJPEG = isMJPG;
            foundAny = true;
        }
    }

    // Sort enumerated modes cleanly: 1080p -> 720p -> 1440p -> 4K -> descending area, then descending fps, then YUY2 -> NV12 -> BGRA -> MJPG
    std::sort(outModes.begin(), outModes.end(), [](const SD_CaptureModeInfo& a, const SD_CaptureModeInfo& b) {
        int ra = ResolutionSortRank(a.width, a.height);
        int rb = ResolutionSortRank(b.width, b.height);
        if (ra != rb) return ra < rb;
        int64_t areaA = static_cast<int64_t>(a.width) * a.height;
        int64_t areaB = static_cast<int64_t>(b.width) * b.height;
        if (areaA != areaB) return areaA > areaB;
        if (a.width != b.width) return a.width > b.width;
        if (std::fabs(a.fps - b.fps) > 0.05) return a.fps > b.fps;
        return FormatSortRank(a.formatName) < FormatSortRank(b.formatName);
    });

    if (foundForced) {
        outBest = forcedInfo;
        outUsedForcedMode = true;
        foundAny = true;
    }

    if (!foundAny) return false;

    // Configure native type first so UVC device negotiates the exact uncompressed mode & highest fps
    ComPtr<IMFMediaType> nativeMt;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, outBest.mediaTypeIndex, &nativeMt))) {
        if (outBest.fpsNum > 0 && outBest.fpsDen > 0) {
            MFSetAttributeRatio(nativeMt.Get(), MF_MT_FRAME_RATE, outBest.fpsNum, outBest.fpsDen);
        }
        reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nativeMt.Get());
    }

    if (outBest.isMJPEG) {
        // Ask Media Foundation MFT to decode MJPEG straight to NV12
        ComPtr<IMFMediaType> outMt;
        if (SUCCEEDED(MFCreateMediaType(&outMt))) {
            outMt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            outMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            MFSetAttributeSize(outMt.Get(), MF_MT_FRAME_SIZE, outBest.width, outBest.height);
            if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outMt.Get()))) {
                outFrameFmt = CaptureFrameFormat::NV12;
                return true;
            }
            // Fallback to YUY2
            outMt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_YUY2);
            if (SUCCEEDED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outMt.Get()))) {
                outFrameFmt = CaptureFrameFormat::YUY2;
                return true;
            }
        }
    }

    if (outBest.subtype == MFVideoFormat_YUY2) outFrameFmt = CaptureFrameFormat::YUY2;
    else if (outBest.subtype == MFVideoFormat_NV12) outFrameFmt = CaptureFrameFormat::NV12;
    else outFrameFmt = CaptureFrameFormat::BGRA;
    return true;
}

void VideoCaptureEngine::CaptureLoop(std::wstring deviceId, SD_PixelFormatPref pref, int32_t forcedMediaTypeIndex) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool didCoInit = SUCCEEDED(coHr);
    HRESULT mfHr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    bool didMfInit = SUCCEEDED(mfHr);

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    // Lookup friendly name & probe live USB link speed right away
    std::wstring friendlyName = L"USB Capture";
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        for (const auto& d : m_devices) {
            if (deviceId == d.id) { friendlyName = d.name; break; }
        }
    }
    UsbLinkInfo linkInfo = QueryUsbLinkSpeed(deviceId, friendlyName);

    ComPtr<IMFMediaSource> mediaSource;
    ComPtr<IMFSourceReader> reader;

    // Attempt 1: Open directly via symbolic link
    HRESULT hrOpen = E_FAIL;
    {
        ComPtr<IMFAttributes> srcAttrs;
        hrOpen = MFCreateAttributes(&srcAttrs, 2);
        if (SUCCEEDED(hrOpen)) {
            srcAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
            srcAttrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, deviceId.c_str());
            hrOpen = MFCreateDeviceSource(srcAttrs.Get(), &mediaSource);
        }
    }

    // Attempt 2: Fallback to enumerating IMFActivate and calling ActivateObject (handles UVC links cleanly)
    if (FAILED(hrOpen) || !mediaSource) {
        ComPtr<IMFAttributes> enumAttrs;
        if (SUCCEEDED(MFCreateAttributes(&enumAttrs, 1)) &&
            SUCCEEDED(enumAttrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID))) {
            IMFActivate** devs = nullptr;
            UINT32 count = 0;
            if (SUCCEEDED(MFEnumDeviceSources(enumAttrs.Get(), &devs, &count))) {
                for (UINT32 i = 0; i < count; ++i) {
                    WCHAR* linkPtr = nullptr;
                    UINT32 linkLen = 0;
                    if (SUCCEEDED(devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &linkPtr, &linkLen)) && linkPtr) {
                        if (_wcsicmp(linkPtr, deviceId.c_str()) == 0) {
                            hrOpen = devs[i]->ActivateObject(IID_PPV_ARGS(&mediaSource));
                        }
                        CoTaskMemFree(linkPtr);
                    }
                    devs[i]->Release();
                }
                CoTaskMemFree(devs);
            }
        }
    }

    HRESULT hrReader = E_FAIL;
    if (SUCCEEDED(hrOpen) && mediaSource) {
        ComPtr<IMFAttributes> readerAttrs;
        MFCreateAttributes(&readerAttrs, 3);
        readerAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        readerAttrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        readerAttrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        hrReader = MFCreateSourceReaderFromMediaSource(mediaSource.Get(), readerAttrs.Get(), &reader);

        // Fallback without video processing / hardware transform flags if MFT negotiation fails
        if (FAILED(hrReader) || !reader) {
            ComPtr<IMFAttributes> minAttrs;
            MFCreateAttributes(&minAttrs, 1);
            minAttrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            hrReader = MFCreateSourceReaderFromMediaSource(mediaSource.Get(), minAttrs.Get(), &reader);
        }
        if (FAILED(hrReader) || !reader) {
            hrReader = MFCreateSourceReaderFromMediaSource(mediaSource.Get(), nullptr, &reader);
        }
    }

    if (FAILED(hrOpen) || FAILED(hrReader) || !reader) {
        int32_t ver = 0;
        {
            std::lock_guard<std::mutex> lk(m_stateMutex);
            m_availableModes.clear();
            m_activeMediaTypeIndex = -1;
            ver = ++m_modesVersion;
        }
        if (m_renderer) {
            m_renderer->SetCaptureLinkAndModesInfo(
                linkInfo.speed, linkInfo.isBottlenecked, linkInfo.label, -1, forcedMediaTypeIndex, ver);
            wchar_t buf[256]{};
            if (hrOpen == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
                swprintf_s(buf, L"Windows Camera service blocked capture (0x80070490). Move/run ScreenDoor from a local drive (not Google Drive / cloud mount).");
            } else {
                swprintf_s(buf, L"Unable to open USB capture device (open=0x%08X, reader=0x%08X).",
                    static_cast<uint32_t>(hrOpen), static_cast<uint32_t>(hrReader));
            }
            m_renderer->SetCaptureStatus(buf, false);
        }
        if (mediaSource) mediaSource->Shutdown();
        if (didMfInit) MFShutdown();
        if (didCoInit) CoUninitialize();
        return;
    }

    NativeFormatInfo best{};
    CaptureFrameFormat frameFmt = CaptureFrameFormat::NV12;
    std::vector<SD_CaptureModeInfo> enumeratedModes;
    bool usedForced = false;
    if (!SelectBestMediaType(reader.Get(), pref, forcedMediaTypeIndex, best, frameFmt, enumeratedModes, usedForced)) {
        int32_t ver = 0;
        {
            std::lock_guard<std::mutex> lk(m_stateMutex);
            m_availableModes.clear();
            m_activeMediaTypeIndex = -1;
            ver = ++m_modesVersion;
        }
        if (m_renderer) {
            m_renderer->SetCaptureLinkAndModesInfo(
                linkInfo.speed, linkInfo.isBottlenecked, linkInfo.label, -1, forcedMediaTypeIndex, ver);
            m_renderer->SetCaptureStatus(L"No supported video format (YUY2/NV12/MJPEG) found on device.", false);
        }
        if (mediaSource) mediaSource->Shutdown();
        if (didMfInit) MFShutdown();
        if (didCoInit) CoUninitialize();
        return;
    }

    int32_t modesVer = 0;
    int32_t effectiveForced = usedForced ? static_cast<int32_t>(best.mediaTypeIndex) : -1;
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        m_availableModes = std::move(enumeratedModes);
        m_activeMediaTypeIndex = static_cast<int32_t>(best.mediaTypeIndex);
        if (forcedMediaTypeIndex >= 0 && !usedForced) {
            m_forcedMediaTypeIndex = -1;
        }
        modesVer = ++m_modesVersion;
    }

    uint32_t defaultStride = 0;
    {
        ComPtr<IMFMediaType> curMt;
        if (SUCCEEDED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curMt))) {
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(curMt.Get(), MF_MT_FRAME_SIZE, &w, &h);
            if (w > 0 && h > 0) { best.width = w; best.height = h; }
            LONG strideVal = 0;
            if (SUCCEEDED(curMt->GetUINT32(MF_MT_DEFAULT_STRIDE, reinterpret_cast<UINT32*>(&strideVal)))) {
                defaultStride = static_cast<uint32_t>(std::abs(strideVal));
            }
        }
    }

    if (m_renderer) {
        m_renderer->SetCaptureLinkAndModesInfo(
            linkInfo.speed,
            linkInfo.isBottlenecked,
            linkInfo.label,
            static_cast<int32_t>(best.mediaTypeIndex),
            effectiveForced,
            modesVer);
        std::wostringstream oss;
        oss << friendlyName << L" — " << best.width << L"×" << best.height
            << L" @ " << static_cast<int>(std::round(best.maxFps)) << L" fps";
        m_renderer->SetCaptureStatus(oss.str(), true);
        m_renderer->ResetTemporalState();
    }

    while (m_running.load()) {
        DWORD streamIdx = 0;
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        ComPtr<IMFSample> sample;

        HRESULT hr = reader->ReadSample(
            MF_SOURCE_READER_FIRST_VIDEO_STREAM,
            0,
            &streamIdx,
            &flags,
            &timestamp,
            &sample);

        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (m_renderer && m_running.load()) {
                wchar_t buf[256]{};
                swprintf_s(buf, L"Capture signal interrupted (hr=0x%08X, flags=0x%X).",
                    static_cast<uint32_t>(hr), static_cast<uint32_t>(flags));
                m_renderer->SetCaptureStatus(buf, false);
            }
            break;
        }

        if (!sample) continue;
        double arrival = NowSeconds();

        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(sample->ConvertToContiguousBuffer(&buf)) || !buf) continue;

        BYTE* dataPtr = nullptr;
        DWORD maxLen = 0, curLen = 0;
        if (SUCCEEDED(buf->Lock(&dataPtr, &maxLen, &curLen)) && dataPtr && curLen > 0) {
            RawVideoFrame frame{};
            frame.data = dataPtr;
            frame.dataSize = curLen;
            frame.width = best.width;
            frame.height = best.height;
            frame.stride = defaultStride;
            frame.format = frameFmt;
            frame.isMJPEGDecoded = best.isMJPEG;
            frame.arrivalTimeSec = arrival;

            if (m_renderer) {
                m_renderer->IngestRawFrame(frame);
            }
            buf->Unlock();
        }
    }

    if (mediaSource) {
        mediaSource->Shutdown();
    }
    if (didMfInit) MFShutdown();
    if (didCoInit) CoUninitialize();
}

} // namespace sd
