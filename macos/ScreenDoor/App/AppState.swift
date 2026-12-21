import Foundation
import SwiftUI
import os

// MARK: - Core Settings Enums

enum UpscalingMode: String, CaseIterable, Identifiable, Sendable {
    case off = "Off"
    case qhd1440p = "1440p"
    case uhd4k = "4K"

    var id: String { rawValue }

    var label: String {
        switch self {
        case .off: return "Native (1080p)"
        case .qhd1440p: return "MetalFX 1440p"
        case .uhd4k: return "MetalFX 4K"
        }
    }

    var shortLabel: String {
        switch self {
        case .off: return "1080p"
        case .qhd1440p: return "1440p"
        case .uhd4k: return "4K"
        }
    }

    var outputDimensions: (width: Int, height: Int)? {
        switch self {
        case .off: return nil
        case .qhd1440p: return (2560, 1440)
        case .uhd4k: return (3840, 2160)
        }
    }
}

enum FrameInterpolationMode: String, CaseIterable, Identifiable, Sendable {
    case off = "Off"
    case fps30to60 = "30→60"
    case fps60to120 = "60→120"

    var id: String { rawValue }

    var label: String {
        switch self {
        case .off: return "Off (Lowest Latency)"
        case .fps30to60: return "30 → 60 fps"
        case .fps60to120: return "60 → 120 fps"
        }
    }
}

enum CapturePixelFormatPreference: String, CaseIterable, Identifiable, Sendable {
    case auto = "Auto (Uncompressed)"
    case yuy2 = "YUY2 (4:2:2)"
    case nv12 = "NV12 (420v)"

    var id: String { rawValue }

    var description: String {
        switch self {
        case .auto: return "Auto (Best Uncompressed)"
        case .yuy2: return "YUY2 4:2:2 (Uncompressed)"
        case .nv12: return "NV12 (420v)"
        }
    }
}

enum ColorRangeMode: String, CaseIterable, Identifiable, Sendable {
    case limited = "Limited (HDMI)"
    case full = "Full (0–255)"

    var id: String { rawValue }
}

enum ColorMatrixMode: String, CaseIterable, Identifiable, Sendable {
    case bt709 = "BT.709 (HD / HDMI)"
    case bt601 = "BT.601 (SD / Legacy)"

    var id: String { rawValue }
}

enum TestPatternCadence: String, CaseIterable, Identifiable, Sendable {
    case fps60 = "60 fps"
    case fps30 = "30 fps (in 60Hz)"

    var id: String { rawValue }
}

// MARK: - Device Descriptor Structs

struct CaptureDeviceInfo: Identifiable, Hashable, Sendable {
    let id: String
    let name: String
    let isExternal: Bool
}

// MARK: - Thread-Safe Render Settings Snapshot

struct RenderSettingsSnapshot: Sendable {
    var upscaling: UpscalingMode = .off
    var interpolation: FrameInterpolationMode = .off
    var colorRange: ColorRangeMode = .limited
    var colorMatrix: ColorMatrixMode = .bt709
    var sharpness: Float = 0.0
    var displaySyncEnabled: Bool = true
}

// MARK: - Telemetry Snapshot

struct TelemetrySnapshot: Sendable {
    var captureFPS: Double = 0
    var displayFPS: Double = 0
    var gpuTotalMs: Double = 0
    var interpMs: Double = 0
    var upscaleMs: Double = 0
    var captureToPresentMs: Double = 0
    var droppedFrames: Int = 0
    var inputWidth: Int = 0
    var inputHeight: Int = 0
    var outputWidth: Int = 0
    var outputHeight: Int = 0
    var pixelFormatName: String = "—"
    var duplicateDetected: Bool = false
    var interpolatedFrameActive: Bool = false
    var displayRefreshHz: Int = 60
    var recentFrameTimesMs: [Double] = []
}

// MARK: - Observable Application State

@MainActor
@Observable
final class AppState {
    // Render & MetalFX settings
    var upscalingMode: UpscalingMode = .off {
        didSet { syncRenderSettings() }
    }
    var interpolationMode: FrameInterpolationMode = .off {
        didSet {
            syncRenderSettings()
            onInterpolationModeChanged?(interpolationMode)
        }
    }
    var colorRangeMode: ColorRangeMode = .limited {
        didSet { syncRenderSettings() }
    }
    var colorMatrixMode: ColorMatrixMode = .bt709 {
        didSet { syncRenderSettings() }
    }
    var sharpness: Double = 0.0 {
        didSet { syncRenderSettings() }
    }
    var displaySyncEnabled: Bool = true {
        didSet {
            syncRenderSettings()
            onDisplaySyncChanged?(displaySyncEnabled)
        }
    }

    // Capture settings
    var preferredPixelFormat: CapturePixelFormatPreference = .auto {
        didSet { onVideoConfigChanged?() }
    }
    var availableVideoDevices: [CaptureDeviceInfo] = []
    var selectedVideoDeviceID: String? {
        didSet {
            if oldValue != selectedVideoDeviceID {
                onVideoConfigChanged?()
            }
        }
    }

    // Audio settings
    var availableAudioDevices: [CaptureDeviceInfo] = []
    var selectedAudioDeviceID: String? {
        didSet {
            if oldValue != selectedAudioDeviceID {
                onAudioConfigChanged?()
            }
        }
    }
    var isAudioMuted: Bool = false {
        didSet { onAudioGainChanged?() }
    }
    var audioVolume: Float = 1.0 {
        didSet { onAudioGainChanged?() }
    }

    // Test pattern mode (works with or without capture card)
    var isTestPatternActive: Bool = false {
        didSet {
            if oldValue != isTestPatternActive {
                onTestPatternToggled?(isTestPatternActive)
            }
        }
    }
    var testPatternCadence: TestPatternCadence = .fps60 {
        didSet { onTestPatternCadenceChanged?(testPatternCadence) }
    }

    // UI state
    var showTelemetryHUD: Bool = false
    var keepScreenAwake: Bool = true {
        didSet {
            if oldValue != keepScreenAwake {
                onKeepScreenAwakeChanged?(keepScreenAwake)
            }
        }
    }
    var captureStatusMessage: String = "Searching for USB capture card…"
    var isReceivingSignal: Bool = false
    var isMetalFXSpatialSupported: Bool = true
    var isMetalFXInterpSupported: Bool = true
    var gpuName: String = ""

    // Live telemetry (updated at ~4Hz on MainActor)
    var telemetry = TelemetrySnapshot()

    // Lock-protected snapshot for zero-contention reads from render/capture threads
    nonisolated let renderSettingsLock = OSAllocatedUnfairLock(initialState: RenderSettingsSnapshot())

    // Callbacks wired by ScreenDoorController
    var onVideoConfigChanged: (() -> Void)?
    var onAudioConfigChanged: (() -> Void)?
    var onAudioGainChanged: (() -> Void)?
    var onInterpolationModeChanged: ((FrameInterpolationMode) -> Void)?
    var onDisplaySyncChanged: ((Bool) -> Void)?
    var onKeepScreenAwakeChanged: ((Bool) -> Void)?
    var onTestPatternToggled: ((Bool) -> Void)?
    var onTestPatternCadenceChanged: ((TestPatternCadence) -> Void)?

    private func syncRenderSettings() {
        let snap = RenderSettingsSnapshot(
            upscaling: upscalingMode,
            interpolation: interpolationMode,
            colorRange: colorRangeMode,
            colorMatrix: colorMatrixMode,
            sharpness: Float(sharpness),
            displaySyncEnabled: displaySyncEnabled
        )
        renderSettingsLock.withLock { $0 = snap }
    }

    nonisolated func currentRenderSettings() -> RenderSettingsSnapshot {
        renderSettingsLock.withLock { $0 }
    }
}
