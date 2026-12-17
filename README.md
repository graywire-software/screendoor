<img width="512" height="512" alt="ScreenDoor app icon" src="https://github.com/user-attachments/assets/c2e2a925-d7e6-4079-b7e3-cd876425fa2a" />

# ScreenDoor

Playback-only viewer for playing 1080p game consoles (and other HDMI devices) through a USB UVC capture card on Apple Silicon Macs — powered by zero-copy Metal and MetalFX.

## Features

- **Ultra-Low-Latency 1080p 60fps UVC Capture**
  - Automatically prefers true uncompressed UVC streams (`YUY2` 4:2:2 / native `NV12`) over macOS CoreMediaIO MJPEG-decompressed `420v` formats (`Auto (Best Uncompressed)`), avoiding JPEG decode latency and limited-range black-level crushing.
  - Zero-copy `IOSurface` → `CVMetalTextureCache` → Metal compute pipeline supporting `YUY2` (`yuvs`/`2vuy`) and `NV12` (`420v`/`420f`) with selectable **BT.709** / **BT.601** color matrices and **Limited (HDMI)** / **Full (0–255)** range, presented into an explicit **sRGB**-managed `CAMetalLayer` for accurate blacks and reds on Display P3 Macs.
  - Configured for minimal buffering (`alwaysDiscardsLateVideoFrames = true`, `maximumDrawableCount = 2`) with direct capture-driven presentation in native 60fps mode (avoiding out-of-phase display-link latency).
  - Automatically locks 60fps frame duration after `AVCaptureSession.startRunning()` for USB capture cards (such as MacroSilicon UVC dongles) whose macOS driver otherwise resets to 20fps.
- **MetalFX Spatial Upscaling (`1` / `2` / `3`)**
  - Switch live between **Native 1080p**, **MetalFX 1440p**, and **MetalFX 4K** (`MTLFXSpatialScaler`), with optional contrast-adaptive sharpening.
- **MetalFX Frame Interpolation (`Q` / `W` / `E`)**
  - Custom 4-level coarse-to-fine GPU pyramidal Lucas-Kanade optical flow (`OpticalFlow.metal`) feeding Apple's native `MTLFXFrameInterpolator` in a single command buffer.
  - **30 → 60 fps mode**: Detects 30fps duplicate frames inside a 60Hz HDMI stream (and handles native 30Hz streams via half-period timer fallback), interpolating unique frame pairs while keeping static UI/HUD elements steady.
  - **60 → 120 fps mode**: Uses `CAMetalDisplayLink` synced to 120Hz ProMotion panels with FIFO GPU command ordering.
- **Low-Latency USB Audio Passthrough (`M`)**
  - Automatically selects external USB capture audio (`AVCaptureAudioDataOutput`) and routes it through a drift-trimmed ~16 ms stereo Float32 ring buffer into `AVAudioEngine`.
  - Includes a floating Liquid Glass volume slider (`Audio → Adjust volume`) synchronized with the Settings window.
- **Clean Gaming UI & Performance Overlay (`I`)**
  - Distraction-free, full-bleed video canvas with all controls tucked into the native macOS menu bar (**View**, **Video**, **Audio**) and a standalone **Settings** window (`⌘,`).
  - **Keep Screen Awake** (**View → Keep Screen Awake**, enabled by default) prevents macOS display and idle sleep while playing with a game controller.
  - Optional live telemetry HUD (off by default, toggle with `I`) displaying capture FPS, display FPS, GPU time, capture-to-present latency, resolution/format pipeline, and frame-pacing sparkline.
- **Built-in 1080p Motion Test Pattern (`T`)**
  - Generates 1080p 60fps or 30fps-in-60Hz test patterns so you can benchmark and inspect MetalFX upscaling and frame interpolation without a console attached.

## Measured Performance (Apple M1 Pro, 120Hz ProMotion, `USB3.0 Video`)

| Mode | Capture → Display | GPU Present | GPU Interp | Capture → Present | Output |
| --- | --- | --- | --- | --- | --- |
| **Native 1080p60** | 60 fps → 60 fps | 0.36 ms | — | 1.02 ms | 1920×1080 |
| **MetalFX 1440p** | 60 fps → 60 fps | 2.44 ms | — | 3.27 ms | 2560×1440 |
| **MetalFX 4K** | 60 fps → 60 fps | 4.32 ms | — | 4.92 ms | 3840×2160 |
| **MetalFX 60 → 120** | 60 fps → 120 fps | 3.12 ms | 8.35 ms | 9.13 ms | 1920×1080 |
| **MetalFX 4K + 60 → 120** | 60 fps → 120 fps | 4.13 ms | 7.01 ms | 7.53 ms | 3840×2160 |

## Menu Bar & Keyboard Shortcuts

| Key | Menu | Action |
| --- | --- | --- |
| `I` | View → Performance Overlay | Toggle Live Telemetry Overlay (Off by Default) |
| — | View → Keep Screen Awake | Prevent Display & Idle Sleep (On by Default) |
| `⌘,` | View → Settings… | Open Settings Window |
| `^⌘F` or Double-Click | View → Enter Full Screen | Toggle Fullscreen |
| `1` / `2` / `3` | Video → MetalFX Spatial Upscaling | Off (1080p) / MetalFX 1440p / MetalFX 4K |
| `Q` / `W` / `E` | Video → MetalFX Frame Interpolation | Off / 30 → 60 fps / 60 → 120 fps |
| — | Video → USB Pixel Format / Range / Matrix | Auto Uncompressed/YUY2/NV12, Limited/Full, BT.709/BT.601 |
| `T` | Video → Capture Device | Toggle 1080p Motion Test Pattern |
| `⌘R` | Video → Capture Device | Refresh Video Devices |
| `M` | Audio → Mute Audio | Mute / Unmute Capture Audio |
| — | Audio → Adjust volume (100%) | Open Floating Liquid Glass Volume Slider |

## Requirements

- **Hardware:** Apple Silicon Mac (`arm64`) and a **USB UVC HDMI capture card** (1080p 60fps recommended). A USB capture card is required to connect your HDMI device — the built-in HDMI port on MacBooks is **output-only** and cannot accept video input.
- **OS:** macOS 26.0 or later (required for `MTLFXFrameInterpolator` and Liquid Glass UI)
- **Build Tools:** Xcode (Swift 6.0); [XcodeGen](https://github.com/yonaskolb/XcodeGen) if regenerating `ScreenDoor.xcodeproj` from `project.yml`

## Building & Running

Open `ScreenDoor.xcodeproj` in Xcode and press **⌘R**, or build from Terminal:

```bash
# Optional: regenerate ScreenDoor.xcodeproj from project.yml
xcodegen generate

# Build Release app
xcodebuild -project ScreenDoor.xcodeproj -scheme ScreenDoor -configuration Release -derivedDataPath build build

# Launch
open build/Build/Products/Release/ScreenDoor.app
```

### Automated Self-Test

ScreenDoor includes a built-in `--self-test` flag that cycles through all upscaling and frame-interpolation modes against your connected capture device and prints live telemetry:

```bash
./build/Build/Products/Release/ScreenDoor.app/Contents/MacOS/ScreenDoor --self-test
```

> **Permissions:** On first launch, macOS will ask for **Camera** (UVC video capture) and **Microphone** (USB audio input) permissions so ScreenDoor can read your capture card's video and audio streams.

## Project Structure

```text
ScreenDoor/
├── App/
│   ├── AppState.swift               # Observable app state & lock-free render snapshot
│   ├── ScreenDoorApp.swift          # App entry, native menu bar, Settings window & self-test
│   ├── Info.plist
│   └── ScreenDoor.entitlements
├── Capture/
│   ├── VideoCaptureEngine.swift     # UVC format selection, 60fps lock & hot-plug
│   ├── AudioPassthroughEngine.swift # Drift-trimmed ~16ms USB audio passthrough
│   └── TestPatternGenerator.swift   # 1080p 60fps / 30fps-in-60Hz motion test pattern
├── Renderer/
│   ├── MetalRenderer.swift          # Zero-copy YUV->BGRA, MetalFX scaling & interpolation
│   ├── OpticalFlowEstimator.swift   # 4-level pyramidal Lucas-Kanade optical flow
│   └── MetalDisplayView.swift       # CAMetalLayer host & 120Hz CAMetalDisplayLink
├── Shaders/
│   ├── VideoConversion.metal        # NV12/YUY2 BT.709/BT.601 kernels & CAS present shader
│   └── OpticalFlow.metal            # Luma pyramid, coarse match, LK refinement & smooth
├── UI/
│   ├── ContentView.swift            # Full-bleed viewport & telemetry overlay host
│   ├── TelemetryHUDView.swift       # Live FPS, GPU time & frame-pacing sparkline
│   ├── SettingsWindowView.swift     # Standalone Settings window
│   └── VolumeHUDPanel.swift         # Floating Liquid Glass volume slider
└── Resources/
    └── screendoor.icon/             # Native Icon Composer Liquid Glass app icon
```

## License

© 2026 Graywire Software. ScreenDoor is released under the [MIT License](LICENSE).
