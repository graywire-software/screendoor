<img width="512" height="512" alt="ScreenDoor app icon" src="https://github.com/user-attachments/assets/c2e2a925-d7e6-4079-b7e3-cd876425fa2a" />

# ScreenDoor

Ultra-low-latency, viewer-only playback application for playing 1080p game consoles (and other HDMI devices) through a USB UVC capture card on **macOS (Apple Silicon / Metal + MetalFX)** and **Windows 11 (DirectX 12 + WinUI 3 + ONNX Runtime DirectML)**.

## Platforms

- **`macos/`** — Native SwiftUI / Metal / MetalFX app for Apple Silicon Macs (`macOS 26.0+`).
- **`windows/`** — Native **WinUI 3 (Fluent Design)** + **C++20 DirectX 12** + **ONNX Runtime DirectML** app for **Windows 11**, hardware-agnostic across **NVIDIA, AMD, and Intel** DX12 GPUs.

---

## Features

- **Ultra-Low-Latency 1080p 60fps UVC Capture**
  - Automatically prefers true uncompressed UVC streams (`YUY2` 4:2:2 / native `NV12`) over MJPEG formats (`Auto (Best Uncompressed)`), avoiding JPEG decode latency and limited-range black-level crushing.
  - GPU compute shaders for `YUY2` and `NV12` → RGB conversion with selectable **BT.709** / **BT.601** color matrices and **Limited (16–235 HDMI)** / **Full (0–255)** range.
  - Minimal swapchain buffering with direct capture-driven presentation in native 60fps mode.
- **Hardware-Agnostic Spatial Upscaling (`1` / `2` / `3`)**
  - Switch live between **Native 1080p**, **1440p**, and **4K**:
    - **Windows 11:** Pure DirectX 12 HLSL **AMD FidelityFX Super Resolution 1.0 (EASU + RCAS)** — runs identically on NVIDIA, AMD, and Intel GPUs.
    - **macOS:** Apple `MTLFXSpatialScaler` with optional contrast-adaptive sharpening.
- **Real-Time Frame Interpolation (`Q` / `W` / `E`)**
  - **Windows 11:** Zero-copy **DirectX 12 `ID3D12Resource` ↔ ONNX Runtime DirectML (`Ort::IoBinding`)** running a lightweight **RIFE v4.25 Lite FP16** model with static-shape DirectML graph compilation (`540p Perf` / `720p Fast` / `1080p Native`) — hardware-agnostic across NVIDIA, AMD, and Intel GPUs.
  - **macOS:** Custom 4-level pyramidal Lucas-Kanade optical flow (`OpticalFlow.metal`) feeding `MTLFXFrameInterpolator`.
  - **30 → 60 fps mode:** Detects 30fps duplicate frames inside a 60Hz HDMI stream (with 16ms timer fallback for native 30Hz streams), interpolating unique frame pairs while keeping static UI/HUD elements steady.
  - **60 → 120 fps mode:** Pipelined 120Hz presentation pacing (`CAMetalDisplayLink` on macOS, high-resolution waitable pacing thread on Windows 11).
- **Low-Latency USB Audio Passthrough (`M`)**
  - Automatically selects external USB HDMI capture audio (avoiding built-in microphone feedback) and routes it through an adaptive drift-trimmed **~16 ms** stereo Float32 ring buffer (**WASAPI** event-driven on Windows 11, `AVAudioEngine` on macOS).
- **Clean Gaming UI & Performance Overlay (`I`)**
  - Distraction-free full-bleed video viewport (**WinUI 3 Fluent Design** with Mica Settings window & auto-hiding fullscreen menu bar on Windows 11; Liquid Glass & native menu bar on macOS).
  - **Keep Screen Awake** (on by default) prevents display/idle sleep while playing with a game controller.
  - Optional live telemetry HUD (`I`, off by default) showing capture FPS, display FPS, GPU time, RIFE/interpolation time, capture-to-present latency, resolution/format pipeline, and frame-pacing sparkline.
- **Built-in 1080p Motion Test Pattern (`T`)**
  - Generates 1080p 60fps or 30fps-in-60Hz motion test patterns so you can benchmark upscaling and frame interpolation without a console attached.

---

## Measured Performance

### Windows 11 (NVIDIA GeForce RTX 3080 Ti 12GB, DX12 + FSR 1.0 + ONNX Runtime DirectML `rife_v425_lite_fp16.onnx`)

| Mode | Capture → Display | GPU Present | RIFE DirectML (FP16) | Pipeline | Output | Dropped |
| --- | --- | --- | --- | --- | --- | --- |
| **Native 1080p60** | 60 fps → 60 fps | 1.43 ms | — | 1.74 ms | 1920×1080 | 0 |
| **FSR 1.0 1440p** | 60 fps → 60 fps | 1.30 ms | — | 1.55 ms | 2560×1440 | 0 |
| **FSR 1.0 4K** | 60 fps → 60 fps | 1.37 ms | — | 1.60 ms | 3840×2160 | 0 |
| **RIFE 30 → 60 (720p Fast)** | 60 fps → 60 fps | 1.14 ms | 5.85 ms | 7.19 ms | 1920×1080 | 0 |
| **RIFE 30 → 60 (1080p Native)** | 60 fps → 60 fps | 0.23 ms | 11.42 ms | 11.87 ms | 1920×1080 | 0 |
| **RIFE 60 → 120 (720p Fast)** | 60 fps → 112+ fps | 0.08 ms (async) | Pipelined GPU | — | 1920×1080 | 0 |
| **FSR 4K + RIFE 60 → 120 (Fast)** | 60 fps → 112+ fps | 0.11 ms (async) | Pipelined GPU | — | 3840×2160 | 0 |

### macOS (Apple M1 Pro, 120Hz ProMotion, Metal + MetalFX)

| Mode | Capture → Display | GPU Present | GPU Interp | Capture → Present | Output |
| --- | --- | --- | --- | --- | --- |
| **Native 1080p60** | 60 fps → 60 fps | 0.36 ms | — | 1.02 ms | 1920×1080 |
| **MetalFX 1440p** | 60 fps → 60 fps | 2.44 ms | — | 3.27 ms | 2560×1440 |
| **MetalFX 4K** | 60 fps → 60 fps | 4.32 ms | — | 4.92 ms | 3840×2160 |
| **MetalFX 60 → 120** | 60 fps → 120 fps | 3.12 ms | 8.35 ms | 9.13 ms | 1920×1080 |
| **MetalFX 4K + 60 → 120** | 60 fps → 120 fps | 4.13 ms | 7.01 ms | 7.53 ms | 3840×2160 |

---

## Keyboard Shortcuts

| Key | Action |
| --- | --- |
| `1` / `2` / `3` | Spatial Upscaling: Off (1080p) / 1440p / 4K |
| `Q` / `W` / `E` | Frame Interpolation: Off / 30 → 60 fps / 60 → 120 fps |
| `I` | Toggle Performance Overlay (Off by Default) |
| `T` | Toggle Built-in 1080p Motion Test Pattern |
| `M` | Mute / Unmute Capture Audio |
| `F11` / `^⌘F` or Double-Click | Toggle Fullscreen |
| `Ctrl+,` / `⌘,` | Open Settings Window |
| `Ctrl+R` / `⌘R` | Refresh Capture Devices |

---

## Building & Running (Windows 11)

### Prerequisites

- **OS:** Windows 11 (x64) with any DirectX 12 GPU (**NVIDIA, AMD, or Intel**)
- **Build Tools:**
  - [.NET 8 SDK](https://dotnet.microsoft.com/download/dotnet/8.0) (`winget install Microsoft.DotNet.SDK.8`)
  - Visual Studio 2022 Build Tools with C++ Desktop workload & CMake (`winget install Microsoft.VisualStudio.2022.BuildTools`)
  - *(Optional)* Python 3 with `onnx` and `onnxconverter-common` to convert `rife_v425_lite.onnx` to FP16 (~2× faster DirectML inference)

### Build & Self-Test

```powershell
# Downloads RIFE v4.25 Lite ONNX model (if missing), builds ScreenDoor.Engine.dll (C++20 DX12/DirectML)
# and ScreenDoor.exe (WinUI 3), and optionally runs the GPU benchmark self-test:
.\windows\build.ps1 -Configuration Release -SelfTest

# Launch the WinUI 3 app
.\dist\ScreenDoor-Windows\ScreenDoor.exe
```

---

## Building & Running (macOS)

- **Hardware / OS:** Apple Silicon Mac (`arm64`), macOS 26.0+, Xcode (Swift 6.0)

```bash
cd macos

# Optional: regenerate ScreenDoor.xcodeproj from project.yml
xcodegen generate

# Build Release app
xcodebuild -project ScreenDoor.xcodeproj -scheme ScreenDoor -configuration Release -derivedDataPath ../build build

# Launch
open ../build/Build/Products/Release/ScreenDoor.app
```

---

## Project Structure

```text
screendoor/
├── windows/                                   # Windows 11 Port (WinUI 3 + DX12 + ONNX DirectML)
│   ├── build.ps1                              # One-command native C++20 + WinUI 3 build & self-test
│   ├── models/                                # RIFE v4.25 Lite ONNX models (FP16 / FP32)
│   ├── tools/                                 # Model downloader (SHA-256) & FP16 converter
│   ├── ScreenDoor.Engine/                     # Native C++20 DX12 / DirectML / MF / WASAPI DLL
│   │   ├── include/ScreenDoorEngine.h         # C ABI exported to WinUI 3
│   │   ├── shaders/                           # HLSL: VideoConversion, Fsr1 (EASU+RCAS), TensorPack, TestPattern, Present
│   │   └── src/                               # D3D12Renderer, RifeInterpolator, VideoCaptureEngine, AudioPassthroughEngine
│   └── ScreenDoor.App/                        # Modern WinUI 3 (.NET 8) Fluent Design UI
│       ├── Interop/NativeEngine.cs            # P/Invoke + ISwapChainPanelNative COM interop
│       ├── Models/AppState.cs                 # Observable app state & live telemetry
│       ├── Controls/TelemetryHudControl.*     # Live HUD & frame-pacing sparkline
│       └── Views/                             # MainWindow (SwapChainPanel, MenuBar, Volume HUD) & Mica SettingsWindow
└── macos/                                     # macOS App (SwiftUI + Metal + MetalFX)
    ├── project.yml
    ├── ScreenDoor.xcodeproj/
    └── ScreenDoor/
```

## License

© 2026 Graywire Software. ScreenDoor is released under the [MIT License](LICENSE).
