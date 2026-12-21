import SwiftUI
import AppKit

struct ContentView: View {
    @Bindable var state: AppState
    let renderer: MetalRenderer
    let onRefreshDevices: () -> Void

    @State private var hideCursorTask: Task<Void, Never>?

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()

            // Direct zero-copy Metal + MetalFX display surface
            MetalDisplayView(
                renderer: renderer,
                interpolationMode: state.interpolationMode,
                displaySyncEnabled: state.displaySyncEnabled
            )
            .ignoresSafeArea()
            .onTapGesture(count: 2) {
                NSApp.keyWindow?.toggleFullScreen(nil)
            }

            // Empty / waiting state overlay when no frames have arrived yet
            if !state.isTestPatternActive && state.telemetry.captureFPS < 1 {
                VStack(spacing: 14) {
                    Image(systemName: "tv.and.mediabox")
                        .font(.system(size: 44, weight: .light))
                        .foregroundStyle(.white.opacity(0.6))
                    Text("ScreenDoor")
                        .font(.system(size: 22, weight: .semibold))
                        .foregroundStyle(.white)
                    Text(state.captureStatusMessage)
                        .font(.system(size: 13))
                        .foregroundStyle(.white.opacity(0.65))
                        .multilineTextAlignment(.center)
                        .frame(maxWidth: 420)
                    HStack(spacing: 10) {
                        Button("Refresh Capture Cards") {
                            onRefreshDevices()
                        }
                        .buttonStyle(.borderedProminent)

                        Button("Launch 1080p Test Pattern") {
                            state.isTestPatternActive = true
                        }
                        .buttonStyle(.bordered)
                    }
                    .padding(.top, 4)
                }
                .padding(28)
                .background(.black.opacity(0.72), in: RoundedRectangle(cornerRadius: 16, style: .continuous))
                .overlay(
                    RoundedRectangle(cornerRadius: 16, style: .continuous)
                        .stroke(.white.opacity(0.14), lineWidth: 1)
                )
            }

            // Optional Performance Overlay (toggle via View -> Performance Overlay or I)
            if state.showTelemetryHUD {
                VStack {
                    HStack {
                        TelemetryHUDView(
                            telemetry: state.telemetry,
                            upscaling: state.upscalingMode,
                            interpolation: state.interpolationMode,
                            isTestPattern: state.isTestPatternActive
                        )
                        .padding(.leading, 16)
                        .padding(.top, 16)
                        Spacer()
                    }
                    Spacer()
                }
                .allowsHitTesting(false)
            }
        }
        .frame(minWidth: 960, minHeight: 540)
        .onContinuousHover { phase in
            switch phase {
            case .active:
                NSCursor.setHiddenUntilMouseMoves(false)
                scheduleCursorHideInFullscreen()
            case .ended:
                hideCursorTask?.cancel()
            }
        }
        .preferredColorScheme(.dark)
    }

    private func scheduleCursorHideInFullscreen() {
        hideCursorTask?.cancel()
        hideCursorTask = Task { @MainActor in
            try? await Task.sleep(for: .seconds(2.5))
            guard !Task.isCancelled else { return }
            if NSApp.keyWindow?.styleMask.contains(.fullScreen) == true {
                NSCursor.setHiddenUntilMouseMoves(true)
            }
        }
    }
}
