#include "EngineController.h"
#include <cstdio>

namespace sd {

namespace fs = std::filesystem;

EngineController::~EngineController() {
    Shutdown();
}

std::wstring EngineController::ResolveShaderDir(const std::wstring& appDir) {
    std::vector<fs::path> candidates;
    if (!appDir.empty()) {
        fs::path base(appDir);
        candidates.push_back(base / L"shaders");
        candidates.push_back(base / L"ScreenDoor.Engine" / L"shaders");
        // Walk up a few parent directories for dev runs from bin/x64/Release/...
        fs::path cur = base;
        for (int i = 0; i < 6; ++i) {
            candidates.push_back(cur / L"ScreenDoor.Engine" / L"shaders");
            candidates.push_back(cur / L"windows" / L"ScreenDoor.Engine" / L"shaders");
            if (!cur.has_parent_path() || cur == cur.parent_path()) break;
            cur = cur.parent_path();
        }
    }
    for (const auto& p : candidates) {
        if (fs::exists(p / L"VideoConversion.hlsl")) {
            return p.wstring();
        }
    }
    return (fs::path(appDir) / L"shaders").wstring();
}

std::wstring EngineController::ResolveModelPath(const std::wstring& appDir, const std::wstring& overridePath) {
    if (!overridePath.empty() && fs::exists(overridePath)) {
        return overridePath;
    }

    const std::vector<std::wstring> filenames = {
        L"rife_v425_lite_fp16.onnx",
        L"rife_v425_lite.onnx"
    };

    std::vector<fs::path> searchDirs;
    if (!appDir.empty()) {
        fs::path cur(appDir);
        searchDirs.push_back(cur / L"models");
        for (int i = 0; i < 6; ++i) {
            searchDirs.push_back(cur / L"models");
            searchDirs.push_back(cur / L"windows" / L"models");
            if (!cur.has_parent_path() || cur == cur.parent_path()) break;
            cur = cur.parent_path();
        }
    }

    for (const auto& dir : searchDirs) {
        for (const auto& fname : filenames) {
            fs::path full = dir / fname;
            if (fs::exists(full)) {
                return full.wstring();
            }
        }
    }
    return L"";
}

bool EngineController::Initialize(const std::wstring& appDir, const std::wstring& modelPathOverride) {
    std::wstring shaderDir = ResolveShaderDir(appDir);
    std::wstring modelPath = ResolveModelPath(appDir, modelPathOverride);

    if (!m_renderer.Initialize(shaderDir, modelPath)) {
        return false;
    }
    m_videoCapture.Start();
    m_audio.Start();
    return true;
}

void EngineController::Shutdown() {
    m_testPattern.Stop();
    m_videoCapture.Stop();
    m_audio.Stop();
    m_renderer.Shutdown();
}

void EngineController::SetTestPattern(bool enabled, SD_TestPatternCadence cadence) {
    m_testPatternActive = enabled;
    m_renderer.ResetTemporalState();
    if (enabled) {
        m_videoCapture.SetPausedForTestPattern(true);
        m_testPattern.Start(cadence);
    } else {
        m_testPattern.Stop();
        m_videoCapture.SetPausedForTestPattern(false);
    }
}

int32_t EngineController::RunSelfTest(bool useTestPattern) {
    struct Stage {
        const char* name;
        SD_UpscalingMode upscale;
        SD_InterpolationMode interp;
        SD_RifeQuality rifeQuality;
        SD_TestPatternCadence cadence;
    };

    const Stage stages[] = {
        { "Native 1080p60",                SD_UPSCALE_OFF,       SD_INTERP_OFF,      SD_RIFE_QUALITY_FAST,   SD_CADENCE_60FPS },
        { "FSR 1.0 1440p",                 SD_UPSCALE_FSR_1440P, SD_INTERP_OFF,      SD_RIFE_QUALITY_FAST,   SD_CADENCE_60FPS },
        { "FSR 1.0 4K",                    SD_UPSCALE_FSR_4K,    SD_INTERP_OFF,      SD_RIFE_QUALITY_FAST,   SD_CADENCE_60FPS },
        { "RIFE 30->60 (720p Fast)",       SD_UPSCALE_OFF,       SD_INTERP_30_TO_60, SD_RIFE_QUALITY_FAST,   SD_CADENCE_30FPS_IN_60HZ },
        { "RIFE 30->60 (1080p Native)",    SD_UPSCALE_OFF,       SD_INTERP_30_TO_60, SD_RIFE_QUALITY_NATIVE, SD_CADENCE_30FPS_IN_60HZ },
        { "RIFE 60->120 (720p Fast)",      SD_UPSCALE_OFF,       SD_INTERP_60_TO_120,SD_RIFE_QUALITY_FAST,   SD_CADENCE_60FPS },
        { "RIFE 60->120 (540p Perf)",      SD_UPSCALE_OFF,       SD_INTERP_60_TO_120,SD_RIFE_QUALITY_PERF,   SD_CADENCE_60FPS },
        { "FSR 4K + RIFE 60->120 (Fast)",  SD_UPSCALE_FSR_4K,    SD_INTERP_60_TO_120,SD_RIFE_QUALITY_FAST,   SD_CADENCE_60FPS }
    };

    if (useTestPattern) {
        SetTestPattern(true, SD_CADENCE_60FPS);
    }

    auto initSnap = m_renderer.GetTelemetrySnapshot();
    wprintf(L"[SELF-TEST] GPU: %s\n", initSnap.gpuName);
    wprintf(L"[SELF-TEST] RIFE: %s\n", initSnap.rifeStatusMessage);
    fflush(stdout);

    Sleep(1000);

    for (const auto& s : stages) {
        if (useTestPattern) {
            m_testPattern.SetCadence(s.cadence);
        }
        SD_RenderSettings rs{};
        rs.upscalingMode = s.upscale;
        rs.interpolationMode = s.interp;
        rs.rifeQuality = s.rifeQuality;
        rs.colorRange = SD_RANGE_LIMITED;
        rs.colorMatrix = SD_MATRIX_BT709;
        rs.sharpness = 0.15f;
        rs.displaySyncEnabled = 0; // Uncapped during benchmark to measure true GPU/DirectML headroom
        m_renderer.UpdateSettings(rs);

        // Allow DirectML one-time shader/metacommand compilation warmup when entering a new RIFE size
        Sleep(s.interp != SD_INTERP_OFF ? 3200 : 1800);
        SD_TelemetrySnapshot t = m_renderer.GetTelemetrySnapshot();
        printf(
            "[SELF-TEST] %-30s | cap=%5.1f fps | disp=%5.1f fps | present=%5.2f ms | rife=%5.2f ms | pipe=%5.2f ms | %dx%d -> %dx%d | dropped=%d\n",
            s.name,
            t.captureFPS,
            t.displayFPS,
            t.gpuTotalMs,
            t.interpMs,
            t.captureToPresentMs,
            t.inputWidth, t.inputHeight,
            t.outputWidth, t.outputHeight,
            t.droppedFrames);
        fflush(stdout);
    }

    if (useTestPattern) {
        SetTestPattern(false, SD_CADENCE_60FPS);
    }
    return 0;
}

} // namespace sd
