import SwiftUI

struct SettingsWindowView: View {
    @Bindable var state: AppState
    let onRefreshDevices: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Text("ScreenDoor Settings")
                    .font(.headline)
                Spacer()
                Button {
                    onRefreshDevices()
                } label: {
                    Label("Refresh Devices", systemImage: "arrow.clockwise")
                        .font(.caption)
                }
                .buttonStyle(.bordered)
                .controlSize(.small)
            }

            Divider()

            // Video Source Section
            VStack(alignment: .leading, spacing: 8) {
                Text("VIDEO CAPTURE")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(.secondary)

                Picker("Capture Card", selection: $state.selectedVideoDeviceID) {
                    if state.availableVideoDevices.isEmpty {
                        Text("No Capture Devices").tag(String?.none)
                    }
                    ForEach(state.availableVideoDevices) { dev in
                        Text(dev.isExternal ? "\(dev.name) (USB)" : dev.name)
                            .tag(Optional(dev.id))
                    }
                }

                Picker("USB Pixel Format", selection: $state.preferredPixelFormat) {
                    ForEach(CapturePixelFormatPreference.allCases) { pref in
                        Text(pref.description).tag(pref)
                    }
                }

                Picker("HDMI Color Range", selection: $state.colorRangeMode) {
                    ForEach(ColorRangeMode.allCases) { range in
                        Text(range.rawValue).tag(range)
                    }
                }

                Picker("Color Matrix", selection: $state.colorMatrixMode) {
                    ForEach(ColorMatrixMode.allCases) { matrix in
                        Text(matrix.rawValue).tag(matrix)
                    }
                }
            }

            Divider()

            // MetalFX & Latency Section
            VStack(alignment: .leading, spacing: 8) {
                Text("METALFX & LATENCY")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(.secondary)

                Picker("Spatial Upscaling", selection: $state.upscalingMode) {
                    ForEach(UpscalingMode.allCases) { mode in
                        Text(mode.label).tag(mode)
                    }
                }
                .disabled(!state.isMetalFXSpatialSupported)

                Picker("Frame Interpolation", selection: $state.interpolationMode) {
                    ForEach(FrameInterpolationMode.allCases) { mode in
                        Text(mode.label).tag(mode)
                    }
                }
                .disabled(!state.isMetalFXInterpSupported)

                HStack {
                    Text("Adaptive Sharpness")
                    Spacer()
                    Text("\(Int((state.sharpness * 200).rounded()))%")
                        .font(.system(.caption, design: .monospaced))
                        .foregroundStyle(.secondary)
                }
                Slider(value: $state.sharpness, in: 0.0...0.5, step: 0.05)

                Toggle("Display VSync (Prevent Tearing)", isOn: $state.displaySyncEnabled)
                    .help("Disable only if you want raw uncapped presentation at the cost of occasional tearing.")
            }

            Divider()

            // Audio Section
            VStack(alignment: .leading, spacing: 8) {
                Text("LOW-LATENCY AUDIO")
                    .font(.system(size: 10, weight: .semibold))
                    .foregroundStyle(.secondary)

                Picker("Audio Input", selection: $state.selectedAudioDeviceID) {
                    Text("None (Disabled)").tag(String?.none)
                    ForEach(state.availableAudioDevices) { dev in
                        Text(dev.isExternal ? "\(dev.name) (USB)" : dev.name)
                            .tag(Optional(dev.id))
                    }
                }

                HStack(spacing: 8) {
                    Button {
                        state.isAudioMuted.toggle()
                    } label: {
                        Image(systemName: state.isAudioMuted ? "speaker.slash.fill" : "speaker.wave.2.fill")
                            .frame(width: 18)
                    }
                    .buttonStyle(.borderless)

                    Slider(
                        value: Binding(
                            get: { Double(state.audioVolume) },
                            set: { newValue in
                                if state.isAudioMuted && newValue > 0.005 {
                                    state.isAudioMuted = false
                                }
                                state.audioVolume = Float(newValue)
                            }
                        ),
                        in: 0.0...1.2
                    )
                    Text("\(Int((state.audioVolume * 100).rounded()))%")
                        .font(.system(.caption, design: .monospaced))
                        .frame(width: 36, alignment: .trailing)
                }
            }

            Divider()

            // Test Pattern Section
            VStack(alignment: .leading, spacing: 8) {
                Toggle("Built-in 1080p Motion Test Pattern (T)", isOn: $state.isTestPatternActive)

                if state.isTestPatternActive {
                    Picker("Pattern Cadence", selection: $state.testPatternCadence) {
                        ForEach(TestPatternCadence.allCases) { cadence in
                            Text(cadence.rawValue).tag(cadence)
                        }
                    }
                    .pickerStyle(.segmented)
                }
            }

            if !state.gpuName.isEmpty {
                Divider()
                HStack {
                    Text("GPU: \(state.gpuName)")
                    Spacer()
                    Text(state.isMetalFXInterpSupported ? "MetalFX Ready" : "Spatial Only")
                        .foregroundStyle(state.isMetalFXInterpSupported ? .green : .yellow)
                }
                .font(.caption2)
                .foregroundStyle(.secondary)
            }
        }
        .padding(18)
        .frame(width: 400)
    }
}
