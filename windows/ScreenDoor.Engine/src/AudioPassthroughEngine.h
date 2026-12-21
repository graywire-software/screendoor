#pragma once

#include "Common.h"
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>

namespace sd {

/// Ultra-low-latency WASAPI USB capture audio passthrough engine.
/// Captures PCM/Float32 from external USB HDMI capture audio endpoint into a
/// lock-protected stereo Float32 ring buffer with adaptive ~16ms drift trimming,
/// and plays directly out via event-driven WASAPI render.
class AudioPassthroughEngine {
public:
    AudioPassthroughEngine() = default;
    ~AudioPassthroughEngine();

    AudioPassthroughEngine(const AudioPassthroughEngine&) = delete;
    AudioPassthroughEngine& operator=(const AudioPassthroughEngine&) = delete;

    void Start();
    void Stop();

    void RefreshDevicesAndStart(bool autoSelectExternal);
    void SelectDevice(const std::wstring& deviceId);
    void SetGain(float volume, bool muted);

    std::vector<SD_DeviceInfo> GetDevices() const;
    std::wstring GetSelectedDeviceId() const;

private:
    static constexpr uint32_t kRingCapacityFrames = 16384;
    static constexpr uint32_t kMaxBufferedFrames  = 2048; // ~42ms ceiling before drift trim
    static constexpr uint32_t kTargetBufferedFrames = 768; // ~16ms target latency

    void StopThreads();
    void StartThreads(const std::wstring& captureDeviceId);
    void CaptureThreadProc(std::wstring captureDeviceId);
    void RenderThreadProc();
    static bool IsLikelyCaptureAudio(const std::wstring& name);

    mutable std::mutex m_stateMutex;
    std::vector<SD_DeviceInfo> m_devices;
    std::wstring m_selectedDeviceId;

    std::mutex m_ringMutex;
    std::vector<float> m_ringBuffer = std::vector<float>(kRingCapacityFrames * 2, 0.0f);
    uint32_t m_readIdx = 0;
    uint32_t m_writeIdx = 0;
    uint32_t m_availableFrames = 0;
    uint32_t m_captureSampleRate = 48000;
    float m_gain = 1.0f;
    bool m_muted = false;

    std::atomic<bool> m_running{false};
    std::thread m_captureThread;
    std::thread m_renderThread;
};

} // namespace sd
