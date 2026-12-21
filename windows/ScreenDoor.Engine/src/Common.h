#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectML.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "ScreenDoorEngine.h"

using Microsoft::WRL::ComPtr;

namespace sd {

inline std::string HrToString(HRESULT hr) {
    std::ostringstream oss;
    oss << "HRESULT 0x" << std::hex << std::uppercase << static_cast<uint32_t>(hr);
    return oss.str();
}

inline void ThrowIfFailed(HRESULT hr, const char* context = "") {
    if (FAILED(hr)) {
        std::string msg = context ? std::string(context) + ": " : "";
        msg += HrToString(hr);
        throw std::runtime_error(msg);
    }
}

inline uint32_t AlignUp(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1u) & ~(alignment - 1u);
}

inline uint64_t AlignUp64(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1ull) & ~(alignment - 1ull);
}

inline double QpcFrequency() {
    static const double freq = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return static_cast<double>(f.QuadPart);
    }();
    return freq;
}

inline double NowSeconds() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / QpcFrequency();
}

inline void CopyWideString(wchar_t* dst, size_t maxChars, const std::wstring& src) {
    if (!dst || maxChars == 0) return;
    size_t n = std::min(maxChars - 1, src.size());
    wmemcpy(dst, src.c_str(), n);
    dst[n] = L'\0';
}

enum class CaptureFrameFormat : uint32_t {
    NV12 = 0,
    YUY2 = 1,
    BGRA = 2,
    RGB32 = 3
};

struct RawVideoFrame {
    const uint8_t* data = nullptr;
    uint32_t dataSize = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    CaptureFrameFormat format = CaptureFrameFormat::NV12;
    bool isMJPEGDecoded = false;
    double arrivalTimeSec = 0.0;
};

} // namespace sd
