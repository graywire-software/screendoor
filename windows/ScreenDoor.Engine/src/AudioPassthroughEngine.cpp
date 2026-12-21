#include "AudioPassthroughEngine.h"
#include <avrt.h>
#include <cwctype>
#include <ksmedia.h>

namespace sd {

namespace {

std::wstring ToLowerW(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

bool IsFloatFormat(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
    }
    return false;
}

} // namespace

AudioPassthroughEngine::~AudioPassthroughEngine() {
    Stop();
}

void AudioPassthroughEngine::Start() {
    RefreshDevicesAndStart(true);
}

void AudioPassthroughEngine::Stop() {
    StopThreads();
}

bool AudioPassthroughEngine::IsLikelyCaptureAudio(const std::wstring& name) {
    std::wstring lower = ToLowerW(name);
    return lower.find(L"hdmi") != std::wstring::npos ||
           lower.find(L"capture") != std::wstring::npos ||
           lower.find(L"digital audio interface") != std::wstring::npos ||
           lower.find(L"macrosilicon") != std::wstring::npos ||
           lower.find(L"usb3.0") != std::wstring::npos ||
           lower.find(L"usb digital") != std::wstring::npos ||
           lower.find(L"elgato") != std::wstring::npos ||
           lower.find(L"avermedia") != std::wstring::npos ||
           lower.find(L"shadowcast") != std::wstring::npos ||
           lower.find(L"cam link") != std::wstring::npos;
}

void AudioPassthroughEngine::RefreshDevicesAndStart(bool autoSelectExternal) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    std::vector<SD_DeviceInfo> found;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        ComPtr<IMMDeviceCollection> collection;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection))) {
            UINT count = 0;
            collection->GetCount(&count);
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> dev;
                if (FAILED(collection->Item(i, &dev))) continue;

                LPWSTR idPtr = nullptr;
                std::wstring id;
                if (SUCCEEDED(dev->GetId(&idPtr)) && idPtr) {
                    id = idPtr;
                    CoTaskMemFree(idPtr);
                }

                std::wstring name = L"Audio Capture Device";
                ComPtr<IPropertyStore> props;
                if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
                    PROPVARIANT pv;
                    PropVariantInit(&pv);
                    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                        name = pv.pwszVal;
                    }
                    PropVariantClear(&pv);
                }

                if (!id.empty()) {
                    SD_DeviceInfo info{};
                    CopyWideString(info.id, 256, id);
                    CopyWideString(info.name, 256, name);
                    info.isExternal = IsLikelyCaptureAudio(name) ? 1 : 0;
                    found.push_back(info);
                }
            }
        }
    }

    std::sort(found.begin(), found.end(), [](const SD_DeviceInfo& a, const SD_DeviceInfo& b) {
        if (a.isExternal != b.isExternal) return a.isExternal > b.isExternal;
        return _wcsicmp(a.name, b.name) < 0;
    });

    std::wstring chosen;
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        m_devices = found;

        bool currentStillExists = false;
        for (const auto& d : found) {
            if (m_selectedDeviceId == d.id) { currentStillExists = true; break; }
        }

        if (!currentStillExists || (autoSelectExternal && m_selectedDeviceId.empty())) {
            // Only auto-select external USB capture audio — never auto-feedback user's microphone!
            m_selectedDeviceId.clear();
            for (const auto& d : found) {
                if (d.isExternal) {
                    m_selectedDeviceId = d.id;
                    break;
                }
            }
        }
        chosen = m_selectedDeviceId;
    }

    if (chosen.empty()) {
        StopThreads();
    } else {
        StartThreads(chosen);
    }
}

void AudioPassthroughEngine::SelectDevice(const std::wstring& deviceId) {
    {
        std::lock_guard<std::mutex> lk(m_stateMutex);
        m_selectedDeviceId = deviceId;
    }
    if (deviceId.empty()) {
        StopThreads();
    } else {
        StartThreads(deviceId);
    }
}

void AudioPassthroughEngine::SetGain(float volume, bool muted) {
    std::lock_guard<std::mutex> lk(m_ringMutex);
    m_gain = std::clamp(volume, 0.0f, 1.5f);
    m_muted = muted;
}

std::vector<SD_DeviceInfo> AudioPassthroughEngine::GetDevices() const {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    return m_devices;
}

std::wstring AudioPassthroughEngine::GetSelectedDeviceId() const {
    std::lock_guard<std::mutex> lk(m_stateMutex);
    return m_selectedDeviceId;
}

void AudioPassthroughEngine::StopThreads() {
    m_running.store(false);
    if (m_captureThread.joinable()) m_captureThread.join();
    if (m_renderThread.joinable()) m_renderThread.join();

    std::lock_guard<std::mutex> lk(m_ringMutex);
    m_readIdx = 0;
    m_writeIdx = 0;
    m_availableFrames = 0;
}

void AudioPassthroughEngine::StartThreads(const std::wstring& captureDeviceId) {
    StopThreads();
    m_running.store(true);
    m_captureThread = std::thread(&AudioPassthroughEngine::CaptureThreadProc, this, captureDeviceId);
    m_renderThread = std::thread(&AudioPassthroughEngine::RenderThreadProc, this);
}

void AudioPassthroughEngine::CaptureThreadProc(std::wstring captureDeviceId) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> captureClient;
    HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    WAVEFORMATEX* mixFmt = nullptr;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDevice(captureDeviceId.c_str(), &device);
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mixFmt);

    if (SUCCEEDED(hr) && mixFmt && eventHandle) {
        {
            std::lock_guard<std::mutex> lk(m_ringMutex);
            m_captureSampleRate = mixFmt->nSamplesPerSec;
        }
        // 10ms low-latency buffer
        REFERENCE_TIME hnsBuf = 100000;
        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            hnsBuf, 0, mixFmt, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(eventHandle);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&captureClient));
        if (SUCCEEDED(hr)) hr = client->Start();
    }

    if (SUCCEEDED(hr) && captureClient && mixFmt) {
        const bool isFloat = IsFloatFormat(mixFmt);
        const uint32_t channels = std::max<uint32_t>(1, mixFmt->nChannels);
        const uint32_t bitsPerSample = mixFmt->wBitsPerSample;

        while (m_running.load()) {
            WaitForSingleObject(eventHandle, 25);
            if (!m_running.load()) break;

            UINT32 packetFrames = 0;
            while (SUCCEEDED(captureClient->GetNextPacketSize(&packetFrames)) && packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 framesAvail = 0;
                DWORD flags = 0;
                if (FAILED(captureClient->GetBuffer(&data, &framesAvail, &flags, nullptr, nullptr))) break;

                if (framesAvail > 0) {
                    bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                    std::lock_guard<std::mutex> lk(m_ringMutex);

                    // Adaptive drift trim: keep audio buffered latency right around ~16ms
                    if (m_availableFrames + framesAvail > kMaxBufferedFrames) {
                        uint32_t excess = (m_availableFrames + framesAvail) - kTargetBufferedFrames;
                        uint32_t drop = std::min(excess, m_availableFrames);
                        m_readIdx = (m_readIdx + drop) % kRingCapacityFrames;
                        m_availableFrames -= drop;
                    }

                    uint32_t writable = std::min(framesAvail, kRingCapacityFrames - m_availableFrames);
                    for (uint32_t i = 0; i < writable; ++i) {
                        float l = 0.0f, r = 0.0f;
                        if (!silent && data) {
                            if (isFloat && bitsPerSample == 32) {
                                const float* f = reinterpret_cast<const float*>(data) + i * channels;
                                l = f[0];
                                r = (channels >= 2) ? f[1] : f[0];
                            } else if (!isFloat && bitsPerSample == 16) {
                                const int16_t* s = reinterpret_cast<const int16_t*>(data) + i * channels;
                                l = s[0] / 32768.0f;
                                r = ((channels >= 2) ? s[1] : s[0]) / 32768.0f;
                            }
                        }
                        uint32_t idx = (m_writeIdx + i) % kRingCapacityFrames;
                        m_ringBuffer[idx * 2 + 0] = l;
                        m_ringBuffer[idx * 2 + 1] = r;
                    }
                    m_writeIdx = (m_writeIdx + writable) % kRingCapacityFrames;
                    m_availableFrames += writable;
                }

                captureClient->ReleaseBuffer(framesAvail);
            }
        }
        client->Stop();
    }

    if (mixFmt) CoTaskMemFree(mixFmt);
    if (eventHandle) CloseHandle(eventHandle);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

void AudioPassthroughEngine::RenderThreadProc() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD taskIdx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);

    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> renderClient;
    HANDLE eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    WAVEFORMATEX* mixFmt = nullptr;
    UINT32 bufferFrames = 0;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (SUCCEEDED(hr)) hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
    if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mixFmt);

    if (SUCCEEDED(hr) && mixFmt && eventHandle) {
        // Request 48kHz stereo Float32 with Windows WASAPI auto-convert PCM if output sample rate differs
        WAVEFORMATEX desired{};
        desired.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        desired.nChannels = 2;
        desired.nSamplesPerSec = 48000;
        desired.wBitsPerSample = 32;
        desired.nBlockAlign = 8;
        desired.nAvgBytesPerSec = 48000 * 8;

        {
            std::lock_guard<std::mutex> lk(m_ringMutex);
            if (m_captureSampleRate > 0) {
                desired.nSamplesPerSec = m_captureSampleRate;
                desired.nAvgBytesPerSec = m_captureSampleRate * 8;
            }
        }

        REFERENCE_TIME hnsBuf = 160000; // 16ms
        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            hnsBuf, 0, &desired, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(eventHandle);
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&bufferFrames);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&renderClient));
        if (SUCCEEDED(hr)) hr = client->Start();
    }

    if (SUCCEEDED(hr) && renderClient && bufferFrames > 0) {
        while (m_running.load()) {
            WaitForSingleObject(eventHandle, 25);
            if (!m_running.load()) break;

            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) break;
            if (padding >= bufferFrames) continue;

            UINT32 toWrite = bufferFrames - padding;
            BYTE* dstBytes = nullptr;
            if (FAILED(renderClient->GetBuffer(toWrite, &dstBytes)) || !dstBytes) continue;

            float* dst = reinterpret_cast<float*>(dstBytes);
            {
                std::lock_guard<std::mutex> lk(m_ringMutex);
                float gain = m_muted ? 0.0f : m_gain;
                uint32_t toRead = std::min(toWrite, m_availableFrames);
                for (uint32_t i = 0; i < toRead; ++i) {
                    uint32_t idx = (m_readIdx + i) % kRingCapacityFrames;
                    dst[i * 2 + 0] = m_ringBuffer[idx * 2 + 0] * gain;
                    dst[i * 2 + 1] = m_ringBuffer[idx * 2 + 1] * gain;
                }
                m_readIdx = (m_readIdx + toRead) % kRingCapacityFrames;
                m_availableFrames -= toRead;

                if (toRead < toWrite) {
                    memset(dst + toRead * 2, 0, static_cast<size_t>(toWrite - toRead) * 2 * sizeof(float));
                }
            }
            renderClient->ReleaseBuffer(toWrite, 0);
        }
        client->Stop();
    }

    if (mixFmt) CoTaskMemFree(mixFmt);
    if (eventHandle) CloseHandle(eventHandle);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
}

} // namespace sd
