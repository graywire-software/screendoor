import Foundation
import CoreVideo
import CoreGraphics

/// Built-in 1080p 60Hz (or 30fps-in-60Hz) motion test pattern generator.
/// Lets the user visually verify MetalFX 1440p/4K upscaling and 30->60 / 60->120 frame interpolation
/// even before plugging in the Switch!
final class TestPatternGenerator: @unchecked Sendable {
    private let renderer: MetalRenderer
    private var timer: DispatchSourceTimer?
    private var frameCounter: Int = 0
    private var cadence: TestPatternCadence = .fps60
    private var pixelBufferPool: [CVPixelBuffer] = []
    private var poolIndex: Int = 0
    private let width = 1920
    private let height = 1080

    init(renderer: MetalRenderer) {
        self.renderer = renderer
        allocateBuffers()
    }

    deinit {
        stop()
    }

    func setCadence(_ cadence: TestPatternCadence) {
        renderer.ingestQueue.async { [weak self] in
            self?.cadence = cadence
        }
    }

    func start(cadence: TestPatternCadence) {
        renderer.ingestQueue.async { [weak self] in
            guard let self else { return }
            self.cadence = cadence
            self.frameCounter = 0
            self.timer?.cancel()

            let t = DispatchSource.makeTimerSource(flags: .strict, queue: self.renderer.ingestQueue)
            t.schedule(deadline: .now(), repeating: .microseconds(16_667), leeway: .microseconds(500))
            t.setEventHandler { [weak self] in
                self?.emitFrame()
            }
            self.timer = t
            t.resume()
        }
    }

    func stop() {
        renderer.ingestQueue.async { [weak self] in
            self?.timer?.cancel()
            self?.timer = nil
        }
    }

    private func allocateBuffers() {
        let attrs: [String: Any] = [
            kCVPixelBufferIOSurfacePropertiesKey as String: [:],
            kCVPixelBufferMetalCompatibilityKey as String: true,
            kCVPixelBufferCGImageCompatibilityKey as String: true,
            kCVPixelBufferCGBitmapContextCompatibilityKey as String: true
        ]
        for _ in 0..<3 {
            var pb: CVPixelBuffer?
            let st = CVPixelBufferCreate(
                kCFAllocatorDefault,
                width,
                height,
                kCVPixelFormatType_32BGRA,
                attrs as CFDictionary,
                &pb
            )
            if st == kCVReturnSuccess, let pb {
                pixelBufferPool.append(pb)
            }
        }
    }

    private func emitFrame() {
        guard !pixelBufferPool.isEmpty else { return }

        // In 30fps-in-60Hz mode, advance motion only every 2nd 60Hz tick (exact Switch 30fps HDMI behavior!)
        let isDuplicateSlot = (cadence == .fps30) && (frameCounter % 2 == 1)
        let motionStep = (cadence == .fps30) ? (frameCounter / 2) : frameCounter
        let t = Double(motionStep) / ((cadence == .fps30) ? 30.0 : 60.0)
        frameCounter += 1

        if isDuplicateSlot {
            // Re-submit exact previous buffer to faithfully simulate Switch 30fps over 60Hz HDMI
            let prevIdx = (poolIndex + pixelBufferPool.count - 1) % pixelBufferPool.count
            renderer.ingest(pixelBuffer: pixelBufferPool[prevIdx])
            return
        }

        let pb = pixelBufferPool[poolIndex]
        poolIndex = (poolIndex + 1) % pixelBufferPool.count
        renderPattern(into: pb, time: t)
        renderer.ingest(pixelBuffer: pb)
    }

    private func renderPattern(into pixelBuffer: CVPixelBuffer, time: Double) {
        guard CVPixelBufferLockBaseAddress(pixelBuffer, []) == kCVReturnSuccess else { return }
        defer { CVPixelBufferUnlockBaseAddress(pixelBuffer, []) }

        guard let base = CVPixelBufferGetBaseAddress(pixelBuffer) else { return }
        let bytesPerRow = CVPixelBufferGetBytesPerRow(pixelBuffer)
        let cs = CGColorSpace(name: CGColorSpace.sRGB) ?? CGColorSpaceCreateDeviceRGB()
        let bitmapInfo = CGBitmapInfo.byteOrder32Little.rawValue | CGImageAlphaInfo.premultipliedFirst.rawValue

        guard let ctx = CGContext(
            data: base,
            width: width,
            height: height,
            bitsPerComponent: 8,
            bytesPerRow: bytesPerRow,
            space: cs,
            bitmapInfo: bitmapInfo
        ) else { return }

        // Deep charcoal background
        ctx.setFillColor(red: 0.06, green: 0.07, blue: 0.09, alpha: 1.0)
        ctx.fill(CGRect(x: 0, y: 0, width: width, height: height))

        // Fine scrolling perspective grid (great for testing MetalFX spatial upscaling sharpness & motion)
        let scrollX = CGFloat((time * 240.0).truncatingRemainder(dividingBy: 80.0))
        ctx.setStrokeColor(red: 0.16, green: 0.19, blue: 0.25, alpha: 1.0)
        ctx.setLineWidth(1.5)
        ctx.beginPath()
        var gx = scrollX
        while gx < CGFloat(width) {
            ctx.move(to: CGPoint(x: gx, y: 0))
            ctx.addLine(to: CGPoint(x: gx, y: CGFloat(height)))
            gx += 80
        }
        for gy in stride(from: CGFloat(0), to: CGFloat(height), by: 80) {
            ctx.move(to: CGPoint(x: 0, y: gy))
            ctx.addLine(to: CGPoint(x: CGFloat(width), y: gy))
        }
        ctx.strokePath()

        // Smooth sweeping UFO / motion bar (makes 30->60 and 60->120 smoothness immediately visible!)
        let barPeriod = 1.6
        let phase = (time.truncatingRemainder(dividingBy: barPeriod)) / barPeriod
        let barX = CGFloat(140.0 + phase * Double(width - 380))
        let barRect = CGRect(x: barX, y: 240, width: 110, height: 260)
        ctx.setFillColor(red: 0.20, green: 0.78, blue: 0.98, alpha: 1.0)
        ctx.fill(barRect)
        ctx.setFillColor(red: 1.0, green: 1.0, blue: 1.0, alpha: 1.0)
        ctx.fill(CGRect(x: barX + 16, y: 260, width: 78, height: 220))

        // Second opposite-direction bar (tests bi-directional optical flow separation!)
        let bar2X = CGFloat(Double(width - 250) - phase * Double(width - 380))
        ctx.setFillColor(red: 0.98, green: 0.36, blue: 0.42, alpha: 1.0)
        ctx.fill(CGRect(x: bar2X, y: 580, width: 110, height: 220))
        ctx.setFillColor(red: 1.0, green: 0.85, blue: 0.32, alpha: 1.0)
        ctx.fill(CGRect(x: bar2X + 20, y: 605, width: 70, height: 170))

        // Orbiting crisp diagonal ring (tests diagonal edge sharpness for MetalFX 1440p / 4K!)
        let cx = CGFloat(width) * 0.5 + CGFloat(cos(time * 2.4)) * 340.0
        let cy = CGFloat(height) * 0.5 + CGFloat(sin(time * 2.4)) * 220.0
        ctx.setStrokeColor(red: 0.42, green: 0.96, blue: 0.62, alpha: 1.0)
        ctx.setLineWidth(6.0)
        ctx.strokeEllipse(in: CGRect(x: cx - 64, y: cy - 64, width: 128, height: 128))
        ctx.setLineWidth(2.0)
        ctx.strokeEllipse(in: CGRect(x: cx - 34, y: cy - 34, width: 68, height: 68))

        // Static corner HUD badge (tests static HUD stability under frame interpolation!)
        ctx.setFillColor(red: 0.12, green: 0.14, blue: 0.18, alpha: 0.95)
        ctx.fill(CGRect(x: 60, y: 60, width: 320, height: 76))
        ctx.setStrokeColor(red: 0.35, green: 0.40, blue: 0.48, alpha: 1.0)
        ctx.setLineWidth(2.0)
        ctx.stroke(CGRect(x: 60, y: 60, width: 320, height: 76))
    }
}
