#include "ScreenDoorEngine.h"
#include <windows.h>
#include <cstdio>
#include <filesystem>

int wmain(int argc, wchar_t* argv[]) {
    wchar_t exePath[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::filesystem::path appDir = std::filesystem::path(exePath).parent_path();

    const wchar_t* modelOverride = nullptr;
    bool useTestPattern = true;
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--live") == 0) {
            useTestPattern = false;
        } else if (wcscmp(argv[i], L"--model") == 0 && i + 1 < argc) {
            modelOverride = argv[++i];
        }
    }

    SD_EngineHandle engine = SD_CreateEngine(appDir.c_str(), modelOverride);
    if (!engine) {
        fwprintf(stderr, L"[SELF-TEST] Failed to initialize ScreenDoor.Engine\n");
        return 1;
    }

    // Wait briefly for UVC device enumeration & USB link probe
    Sleep(700);
    SD_GpuAdapterInfo gpus[8]{};
    int32_t gpuCount = SD_GetGpuAdapters(engine, gpus, 8);
    wchar_t selGpu[64]{};
    SD_GetSelectedGpuAdapter(engine, selGpu, 64);
    for (int32_t i = 0; i < gpuCount; ++i) {
        wprintf(L"[SELF-TEST] GPU[%d]: %s (%llu MB) id=%s%s\n",
            i, gpus[i].name, static_cast<unsigned long long>(gpus[i].dedicatedVramMB), gpus[i].id,
            wcscmp(gpus[i].id, selGpu) == 0 ? L" [ACTIVE]" : L"");
    }
    SD_DeviceInfo devs[8]{};
    int32_t devCount = SD_GetVideoDevices(engine, devs, 8);
    for (int32_t i = 0; i < devCount; ++i) {
        wprintf(L"[SELF-TEST] Video[%d]: %s | USB=%s (speed=%d, bottlenecked=%d)\n",
            i, devs[i].name, devs[i].usbLinkLabel[0] ? devs[i].usbLinkLabel : L"Unknown",
            devs[i].usbLinkSpeed, devs[i].usbIsBottlenecked);
    }
    SD_CaptureModeInfo modes[256]{};
    int32_t modeCount = SD_GetVideoModes(engine, modes, 256);
    SD_TelemetrySnapshot preSnap{};
    SD_GetTelemetry(engine, &preSnap);
    wprintf(L"[SELF-TEST] Capture Modes: %d enumerated | activeIdx=%d | forcedIdx=%d | USB=%s\n",
        modeCount, preSnap.activeMediaTypeIndex, preSnap.forcedMediaTypeIndex,
        preSnap.usbLinkLabel[0] ? preSnap.usbLinkLabel : L"Unknown");
    for (int32_t i = 0; i < modeCount && i < 6; ++i) {
        wprintf(L"[SELF-TEST]   Mode[%d] idx=%d: %s\n", i, modes[i].mediaTypeIndex, modes[i].label);
    }
    fflush(stdout);

    int32_t rc = SD_RunSelfTest(engine, useTestPattern ? 1 : 0);
    SD_DestroyEngine(engine);
    return rc;
}
