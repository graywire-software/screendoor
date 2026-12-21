#include "EngineController.h"

struct SD_EngineHandle_T {
    sd::EngineController controller;
};

extern "C" {

SD_API SD_EngineHandle SD_CreateEngine(const wchar_t* appDir, const wchar_t* modelPathOverride) {
    auto* handle = new SD_EngineHandle_T();
    std::wstring dir = appDir ? appDir : L"";
    std::wstring model = modelPathOverride ? modelPathOverride : L"";
    if (!handle->controller.Initialize(dir, model)) {
        delete handle;
        return nullptr;
    }
    return handle;
}

SD_API void SD_DestroyEngine(SD_EngineHandle engine) {
    if (!engine) return;
    engine->controller.Shutdown();
    delete engine;
}

SD_API void* SD_GetSwapChain(SD_EngineHandle engine) {
    if (!engine) return nullptr;
    return engine->controller.Renderer().GetSwapChainAddRef();
}

SD_API void SD_ResizeViewport(SD_EngineHandle engine, int32_t pixelWidth, int32_t pixelHeight, float scaleX, float scaleY) {
    if (!engine) return;
    engine->controller.Renderer().ResizeViewport(
        static_cast<uint32_t>(std::max(1, pixelWidth)),
        static_cast<uint32_t>(std::max(1, pixelHeight)),
        scaleX,
        scaleY);
}

SD_API void SD_SetDisplayRefreshHz(SD_EngineHandle engine, int32_t refreshHz) {
    if (!engine) return;
    engine->controller.Renderer().SetDisplayRefreshHz(refreshHz);
}

SD_API void SD_UpdateRenderSettings(SD_EngineHandle engine, const SD_RenderSettings* settings) {
    if (!engine || !settings) return;
    engine->controller.Renderer().UpdateSettings(*settings);
}

SD_API int32_t SD_GetVideoDevices(SD_EngineHandle engine, SD_DeviceInfo* outDevices, int32_t maxCount) {
    if (!engine) return 0;
    auto list = engine->controller.VideoCapture().GetDevices();
    int32_t n = static_cast<int32_t>(list.size());
    if (outDevices && maxCount > 0) {
        int32_t copyN = std::min(n, maxCount);
        for (int32_t i = 0; i < copyN; ++i) outDevices[i] = list[i];
    }
    return n;
}

SD_API void SD_RefreshVideoDevices(SD_EngineHandle engine, int32_t autoSelectExternal) {
    if (!engine) return;
    engine->controller.VideoCapture().RefreshDevicesAndStart(autoSelectExternal != 0);
}

SD_API void SD_SelectVideoDevice(SD_EngineHandle engine, const wchar_t* deviceId, int32_t pixelFormatPref) {
    if (!engine) return;
    engine->controller.VideoCapture().SelectDevice(
        deviceId ? deviceId : L"",
        static_cast<SD_PixelFormatPref>(pixelFormatPref));
}

SD_API void SD_GetSelectedVideoDevice(SD_EngineHandle engine, wchar_t* outDeviceId, int32_t maxChars) {
    if (!engine || !outDeviceId || maxChars <= 0) return;
    sd::CopyWideString(outDeviceId, static_cast<size_t>(maxChars),
        engine->controller.VideoCapture().GetSelectedDeviceId());
}

SD_API int32_t SD_GetVideoModes(SD_EngineHandle engine, SD_CaptureModeInfo* outModes, int32_t maxCount) {
    if (!engine) return 0;
    auto list = engine->controller.VideoCapture().GetAvailableModes();
    int32_t n = static_cast<int32_t>(list.size());
    if (outModes && maxCount > 0) {
        int32_t copyN = std::min(n, maxCount);
        for (int32_t i = 0; i < copyN; ++i) outModes[i] = list[i];
    }
    return n;
}

SD_API void SD_SelectVideoMode(SD_EngineHandle engine, int32_t mediaTypeIndex) {
    if (!engine) return;
    engine->controller.VideoCapture().SelectCaptureMode(mediaTypeIndex);
}

SD_API int32_t SD_GetGpuAdapters(SD_EngineHandle engine, SD_GpuAdapterInfo* outAdapters, int32_t maxCount) {
    if (!engine) return 0;
    auto list = engine->controller.Renderer().GetGpuAdapters();
    int32_t n = static_cast<int32_t>(list.size());
    if (outAdapters && maxCount > 0) {
        int32_t copyN = std::min(n, maxCount);
        for (int32_t i = 0; i < copyN; ++i) outAdapters[i] = list[i];
    }
    return n;
}

SD_API int32_t SD_SelectGpuAdapter(SD_EngineHandle engine, const wchar_t* adapterId) {
    if (!engine || !adapterId) return 0;
    return engine->controller.Renderer().SelectAdapter(adapterId) ? 1 : 0;
}

SD_API void SD_GetSelectedGpuAdapter(SD_EngineHandle engine, wchar_t* outAdapterId, int32_t maxChars) {
    if (!engine || !outAdapterId || maxChars <= 0) return;
    sd::CopyWideString(outAdapterId, static_cast<size_t>(maxChars),
        engine->controller.Renderer().GetSelectedGpuId());
}

SD_API int32_t SD_GetAudioDevices(SD_EngineHandle engine, SD_DeviceInfo* outDevices, int32_t maxCount) {
    if (!engine) return 0;
    auto list = engine->controller.Audio().GetDevices();
    int32_t n = static_cast<int32_t>(list.size());
    if (outDevices && maxCount > 0) {
        int32_t copyN = std::min(n, maxCount);
        for (int32_t i = 0; i < copyN; ++i) outDevices[i] = list[i];
    }
    return n;
}

SD_API void SD_RefreshAudioDevices(SD_EngineHandle engine, int32_t autoSelectExternal) {
    if (!engine) return;
    engine->controller.Audio().RefreshDevicesAndStart(autoSelectExternal != 0);
}

SD_API void SD_SelectAudioDevice(SD_EngineHandle engine, const wchar_t* deviceId) {
    if (!engine) return;
    engine->controller.Audio().SelectDevice(deviceId ? deviceId : L"");
}

SD_API void SD_GetSelectedAudioDevice(SD_EngineHandle engine, wchar_t* outDeviceId, int32_t maxChars) {
    if (!engine || !outDeviceId || maxChars <= 0) return;
    sd::CopyWideString(outDeviceId, static_cast<size_t>(maxChars),
        engine->controller.Audio().GetSelectedDeviceId());
}

SD_API void SD_SetAudioGain(SD_EngineHandle engine, float volume, int32_t muted) {
    if (!engine) return;
    engine->controller.Audio().SetGain(volume, muted != 0);
}

SD_API void SD_SetTestPattern(SD_EngineHandle engine, int32_t enabled, int32_t cadence) {
    if (!engine) return;
    engine->controller.SetTestPattern(enabled != 0, static_cast<SD_TestPatternCadence>(cadence));
}

SD_API void SD_GetTelemetry(SD_EngineHandle engine, SD_TelemetrySnapshot* outSnapshot) {
    if (!engine || !outSnapshot) return;
    *outSnapshot = engine->controller.Renderer().GetTelemetrySnapshot();
}

SD_API int32_t SD_RunSelfTest(SD_EngineHandle engine, int32_t useTestPattern) {
    if (!engine) return -1;
    return engine->controller.RunSelfTest(useTestPattern != 0);
}

} // extern "C"
