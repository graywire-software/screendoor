#pragma once

#include "Common.h"
#include "D3D12Renderer.h"
#include "VideoCaptureEngine.h"
#include "AudioPassthroughEngine.h"
#include "TestPatternGenerator.h"

namespace sd {

class EngineController {
public:
    EngineController() = default;
    ~EngineController();

    bool Initialize(const std::wstring& appDir, const std::wstring& modelPathOverride);
    void Shutdown();

    D3D12Renderer& Renderer() { return m_renderer; }
    VideoCaptureEngine& VideoCapture() { return m_videoCapture; }
    AudioPassthroughEngine& Audio() { return m_audio; }
    TestPatternGenerator& TestPattern() { return m_testPattern; }

    void SetTestPattern(bool enabled, SD_TestPatternCadence cadence);
    int32_t RunSelfTest(bool useTestPattern);

private:
    static std::wstring ResolveShaderDir(const std::wstring& appDir);
    static std::wstring ResolveModelPath(const std::wstring& appDir, const std::wstring& overridePath);

    D3D12Renderer m_renderer;
    VideoCaptureEngine m_videoCapture{ &m_renderer };
    AudioPassthroughEngine m_audio;
    TestPatternGenerator m_testPattern{ &m_renderer };
    bool m_testPatternActive = false;
};

} // namespace sd
