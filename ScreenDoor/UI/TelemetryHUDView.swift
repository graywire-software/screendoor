import SwiftUI

struct TelemetryHUDView: View {
    let telemetry: TelemetrySnapshot
    let upscaling: UpscalingMode
    let interpolation: FrameInterpolationMode
    let isTestPattern: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            HStack(spacing: 8) {
                Circle()
                    .fill(telemetry.captureFPS > 1 ? Color.green : Color.orange)
                    .frame(width: 7, height: 7)

                Text(isTestPattern ? "TEST PATTERN" : "LIVE UVC")
                    .font(.system(size: 10, weight: .bold, design: .monospaced))
                    .foregroundStyle(.white.opacity(0.75))

                Spacer(minLength: 10)

                Text("\(telemetry.displayRefreshHz) Hz Panel")
                    .font(.system(size: 10, weight: .medium, design: .monospaced))
                    .foregroundStyle(.secondary)
            }

            Divider().overlay(.white.opacity(0.12))

            HStack(spacing: 14) {
                metricBlock(
                    title: "CAPTURE",
                    value: String(format: "%.0f fps", telemetry.captureFPS),
                    accent: .white
                )
                metricBlock(
                    title: "DISPLAY",
                    value: String(format: "%.0f fps", telemetry.displayFPS),
                    accent: displayFPSColor
                )
                metricBlock(
                    title: "GPU",
                    value: String(format: "%.1f ms", telemetry.gpuTotalMs),
                    accent: telemetry.gpuTotalMs < 8.5 ? .green : (telemetry.gpuTotalMs < 15 ? .yellow : .orange)
                )
                metricBlock(
                    title: "PIPELINE",
                    value: String(format: "%.1f ms", telemetry.captureToPresentMs),
                    accent: telemetry.captureToPresentMs < 12 ? .cyan : .yellow
                )
            }

            // Pipeline summary line
            HStack(spacing: 6) {
                Text("\(telemetry.inputWidth)×\(telemetry.inputHeight) \(telemetry.pixelFormatName)")
                Text("→")
                    .foregroundStyle(.secondary)
                Text(outputLabel)
                    .foregroundStyle(upscaling == .off ? .white.opacity(0.85) : .cyan)

                if interpolation != .off {
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text("MetalFX \(interpolation.rawValue)")
                        .foregroundStyle(.mint)
                }
            }
            .font(.system(size: 10.5, weight: .medium, design: .monospaced))
            .foregroundStyle(.white.opacity(0.88))

            // Frame time pacing sparkline
            if telemetry.recentFrameTimesMs.count > 4 {
                FramePacingSparkline(
                    samples: telemetry.recentFrameTimesMs,
                    targetMs: interpolation == .fps60to120 ? 8.33 : 16.67
                )
                .frame(height: 22)
            }

            HStack {
                Text("Dropped: \(telemetry.droppedFrames)")
                    .foregroundStyle(telemetry.droppedFrames == 0 ? Color.white.opacity(0.55) : Color.orange)
                Spacer()
                if interpolation == .fps30to60 && telemetry.duplicateDetected {
                    Text("30Hz CADENCE LOCKED")
                        .foregroundStyle(.mint)
                } else if interpolation != .off && telemetry.interpolatedFrameActive {
                    Text("INTERPOLATING")
                        .foregroundStyle(.mint)
                }
            }
            .font(.system(size: 9.5, weight: .medium, design: .monospaced))
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 10)
        .frame(width: 288)
        .background(.black.opacity(0.68), in: RoundedRectangle(cornerRadius: 12, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: 12, style: .continuous)
                .stroke(.white.opacity(0.14), lineWidth: 1)
        )
    }

    private var outputLabel: String {
        if upscaling == .off {
            return "\(telemetry.outputWidth)×\(telemetry.outputHeight)"
        }
        return "MetalFX \(upscaling.shortLabel)"
    }

    private var displayFPSColor: Color {
        switch interpolation {
        case .fps60to120:
            return telemetry.displayFPS >= 105 ? .mint : .yellow
        case .fps30to60, .off:
            return telemetry.displayFPS >= 55 ? .green : .yellow
        }
    }

    private func metricBlock(title: String, value: String, accent: Color) -> some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(title)
                .font(.system(size: 8.5, weight: .semibold, design: .monospaced))
                .foregroundStyle(.white.opacity(0.5))
            Text(value)
                .font(.system(size: 12.5, weight: .bold, design: .monospaced))
                .foregroundStyle(accent)
        }
    }
}

private struct FramePacingSparkline: View {
    let samples: [Double]
    let targetMs: Double

    var body: some View {
        Canvas { ctx, size in
            guard samples.count > 1 else { return }
            let maxMs = max(targetMs * 2.2, 24.0)

            // Reference target line
            let targetY = size.height * (1.0 - min(1.0, targetMs / maxMs))
            var refPath = Path()
            refPath.move(to: CGPoint(x: 0, y: targetY))
            refPath.addLine(to: CGPoint(x: size.width, y: targetY))
            ctx.stroke(refPath, with: .color(.white.opacity(0.18)), style: StrokeStyle(lineWidth: 0.75, dash: [3, 3]))

            // Sparkline path
            var path = Path()
            let stepX = size.width / CGFloat(samples.count - 1)
            for (i, val) in samples.enumerated() {
                let norm = min(1.0, max(0.0, val / maxMs))
                let pt = CGPoint(x: CGFloat(i) * stepX, y: size.height * (1.0 - norm))
                if i == 0 {
                    path.move(to: pt)
                } else {
                    path.addLine(to: pt)
                }
            }
            ctx.stroke(path, with: .color(.cyan.opacity(0.9)), lineWidth: 1.4)
        }
        .background(.white.opacity(0.04), in: RoundedRectangle(cornerRadius: 4))
    }
}
