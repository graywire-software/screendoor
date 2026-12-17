import Foundation
import Metal
import MetalFX
import CoreVideo
import CoreMedia
import QuartzCore
import simd
import os

/// Zero-copy Metal + MetalFX rendering engine for ScreenDoor.
/// Supports:
/// - Native 1080p60 ultra-low-latency capture-driven presentation (zero CVDisplayLink phase lag)
/// - MetalFX Spatial Upscaling (1080p -> 1440p / 4K)
/// - MetalFX Frame Interpolation (30 -> 60 fps with Switch HDMI duplicate detection, and 60 -> 120 fps via CAMetalDisplayLink)
final class MetalRenderer: @unchecked Sendable {
    let device: MTLDevice
    let commandQueue: MTLCommandQueue
    let isSpatialScalerSupported: Bool
    let isFrameInterpolatorSupported: Bool

    private weak var appState: AppState?
    private weak var metalLayer: CAMetalLayer?

    // Serial queue used directly as AVCaptureVideoDataOutput's callback queue (zero thread hop!)
    let ingestQueue = DispatchQueue(label: "com.screendoor.ingest", qos: .userInteractive)

    // Metal pipelines
    private let convertNV12PSO: MTLComputePipelineState
    private let convertYUY2PSO: MTLComputePipelineState
    private let presentPSO: MTLRenderPipelineState
    private let opticalFlow: OpticalFlowEstimator

    // Zero-copy CoreVideo -> Metal texture cache
    private var textureCache: CVMetalTextureCache?

    // Source resolution state
    private var sourceWidth: Int = 0
    private var sourceHeight: Int = 0

    // Triple-buffered private textures for zero GPU stalls between ingest and 120Hz present
    private var colorRing: [MTLTexture] = []
    private var colorRingIndex: Int = 0
    private var lastUniqueColorIndex: Int = -1

    private var interpRing: [MTLTexture] = []
    private var interpRingIndex: Int = 0

    // Constant depth texture (0.5) for MTLFXFrameInterpolator
    private var constantDepthTexture: MTLTexture?

    // MetalFX instances (recreated lazily on resolution/mode changes)
    private var frameInterpolator: MTLFXFrameInterpolator?
    private var spatialScaler: MTLFXSpatialScaler?
    private var spatialScalerMode: UpscalingMode = .off
    private var upscaledTexture: MTLTexture?

    // Lock protecting spatialScaler & presentation state when 60->120 CAMetalDisplayLink is active
    private let presentLock = OSAllocatedUnfairLock()

    // Wrapper to keep CVMetalTexture references alive across Sendable GPU completion handlers
    private final class RetainedCVTextures: @unchecked Sendable {
        let refs: [CVMetalTexture]
        init(_ refs: [CVMetalTexture]) { self.refs = refs }
    }

    // 60->120 DisplayLink presentation handoff slot
    private struct InterpSlotState: @unchecked Sendable {
        var generation: UInt64 = 0
        var interpTexture: MTLTexture?
        var realTexture: MTLTexture?
        var phase: Phase = .idle
        var sourceWidth: Int = 0
        var sourceHeight: Int = 0

        enum Phase: Sendable {
            case idle
            case showInterpolated
            case showReal
        }
    }
    private let slotLock = OSAllocatedUnfairLock(initialState: InterpSlotState())

    // 30->60 cadence & duplicate detection state (accessed strictly on ingestQueue)
    private var lastUniqueLumaSamples: [UInt8] = []
    private var lastFrameLumaSamples: [UInt8] = []
    private var hasUniqueHistory: Bool = false
    private var interpWarmupCount: Int = 0
    private var pendingReal30to60Texture: MTLTexture?
    private var duplicateRunLength: Int = 0
    private var uniqueRunLength: Int = 0
    private var fallback30to60Timer: DispatchWorkItem?
    private var lastInterpMode: FrameInterpolationMode = .off

    // Live telemetry accumulator (lock-protected, sampled at 4Hz by UI)
    private struct MetricsState {
        var captureTimestamps: [CFTimeInterval] = []
        var displayTimestamps: [CFTimeInterval] = []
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
        var interpolatedActive: Bool = false
        var displayRefreshHz: Int = 60
        var recentFrameTimesMs: [Double] = []
        var lastDisplayTick: CFTimeInterval = 0
    }
    private let metricsLock = OSAllocatedUnfairLock(initialState: MetricsState())

    // Uniform structs matching VideoConversion.metal
    private struct ColorConversionUniforms {
        var fullRange: UInt32
        var packedOrder: UInt32
        var colorMatrix: UInt32
        var _pad: UInt32 = 0
    }

    private struct PresentUniforms {
        var scale: SIMD2<Float>
        var sharpness: Float
        var _pad: Float = 0
    }

    init(appState: AppState) throws {
        guard let device = MTLCreateSystemDefaultDevice(),
              let queue = device.makeCommandQueue() else {
            throw NSError(domain: "ScreenDoor.Metal", code: -1, userInfo: [
                NSLocalizedDescriptionKey: "Failed to initialize Metal device or command queue."
            ])
        }

        let library: MTLLibrary
        if let defaultLib = device.makeDefaultLibrary(),
           defaultLib.makeFunction(name: "convertNV12ToBGRA") != nil,
           defaultLib.makeFunction(name: "opticalFlowRefineLK") != nil {
            library = defaultLib
        } else {
            let shaderNames = ["VideoConversion", "OpticalFlow"]
            var combinedSource = ""
            for name in shaderNames {
                guard let url = Bundle.main.url(forResource: name, withExtension: "metal") else {
                    throw NSError(domain: "ScreenDoor.Metal", code: -2, userInfo: [
                        NSLocalizedDescriptionKey: "Missing bundled Metal shader resource: \(name).metal"
                    ])
                }
                let src = try String(contentsOf: url, encoding: .utf8)
                // Strip duplicate #include / using lines when combining into one MTLLibrary
                let cleaned = src
                    .replacingOccurrences(of: "#include <metal_stdlib>", with: "")
                    .replacingOccurrences(of: "using namespace metal;", with: "")
                combinedSource += "\n// --- \(name).metal ---\n" + cleaned
            }
            let header = "#include <metal_stdlib>\nusing namespace metal;\n"
            let opts = MTLCompileOptions()
            opts.mathMode = .fast
            library = try device.makeLibrary(source: header + combinedSource, options: opts)
        }

        self.device = device
        self.commandQueue = queue
        self.appState = appState
        self.isSpatialScalerSupported = MTLFXSpatialScalerDescriptor.supportsDevice(device)
        self.isFrameInterpolatorSupported = MTLFXFrameInterpolatorDescriptor.supportsDevice(device)

        self.convertNV12PSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "convertNV12ToBGRA")!
        )
        self.convertYUY2PSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "convertYUY2ToBGRA")!
        )

        let rpDesc = MTLRenderPipelineDescriptor()
        rpDesc.label = "ScreenDoor.Present"
        rpDesc.vertexFunction = library.makeFunction(name: "presentVertex")
        rpDesc.fragmentFunction = library.makeFunction(name: "presentFragment")
        rpDesc.colorAttachments[0].pixelFormat = .bgra8Unorm
        self.presentPSO = try device.makeRenderPipelineState(descriptor: rpDesc)

        self.opticalFlow = try OpticalFlowEstimator(device: device, library: library)

        var cache: CVMetalTextureCache?
        let cacheAttrs: [String: Any] = [
            kCVMetalTextureCacheMaximumTextureAgeKey as String: 0.25
        ]
        CVMetalTextureCacheCreate(kCFAllocatorDefault, cacheAttrs as CFDictionary, device, nil, &cache)
        self.textureCache = cache

        let gpuName = device.name
        let spatialOK = isSpatialScalerSupported
        let interpOK = isFrameInterpolatorSupported
        Task { @MainActor [weak appState] in
            appState?.gpuName = gpuName
            appState?.isMetalFXSpatialSupported = spatialOK
            appState?.isMetalFXInterpSupported = interpOK
        }
    }

    func attach(metalLayer: CAMetalLayer, displayRefreshHz: Int) {
        self.metalLayer = metalLayer
        metalLayer.device = device
        metalLayer.pixelFormat = .bgra8Unorm
        // Tag output as sRGB (Rec.709 primaries + sRGB display gamma) so Display P3 Macs
        // color-manage accurately without oversaturating reds or lifting shadows.
        metalLayer.colorspace = CGColorSpace(name: CGColorSpace.sRGB)
        metalLayer.framebufferOnly = true
        metalLayer.maximumDrawableCount = 2 // Lowest swapchain latency!
        metalLayer.allowsNextDrawableTimeout = true
        metalLayer.presentsWithTransaction = false
        metricsLock.withLock { $0.displayRefreshHz = displayRefreshHz }
    }

    func updateDisplayRefreshHz(_ hz: Int) {
        metricsLock.withLock { $0.displayRefreshHz = hz }
    }

    func updateDisplaySync(_ enabled: Bool) {
        DispatchQueue.main.async { [weak self] in
            self?.metalLayer?.displaySyncEnabled = enabled
        }
    }

    func resetState() {
        ingestQueue.async { [weak self] in
            guard let self else { return }
            self.fallback30to60Timer?.cancel()
            self.fallback30to60Timer = nil
            self.hasUniqueHistory = false
            self.lastUniqueColorIndex = -1
            self.interpWarmupCount = 0
            self.pendingReal30to60Texture = nil
            self.duplicateRunLength = 0
            self.uniqueRunLength = 0
            self.opticalFlow.resetHistory()
            self.slotLock.withLock { state in
                state.phase = .idle
                state.interpTexture = nil
                state.realTexture = nil
            }
        }
    }

    // Whether the active UVC capture format is CMIO-decompressed from MJPEG (for telemetry display)
    private var activeFormatIsMJPEG: Bool = false

    func setActiveFormatIsMJPEG(_ isMJPEG: Bool) {
        ingestQueue.async { [weak self] in
            self?.activeFormatIsMJPEG = isMJPEG
        }
    }

    // MARK: - Frame Ingestion (called directly on ingestQueue from AVCaptureVideoDataOutput or TestPattern)

    func ingest(pixelBuffer: CVPixelBuffer) {
        let arrivalTime = CACurrentMediaTime()
        let width = CVPixelBufferGetWidth(pixelBuffer)
        let height = CVPixelBufferGetHeight(pixelBuffer)
        let pixelFormat = CVPixelBufferGetPixelFormatType(pixelBuffer)

        guard width > 0, height > 0, let settings = appState?.currentRenderSettings() else { return }

        // Track capture FPS & input metadata
        metricsLock.withLock { m in
            m.captureTimestamps.append(arrivalTime)
            let cutoff = arrivalTime - 1.0
            while let first = m.captureTimestamps.first, first < cutoff {
                m.captureTimestamps.removeFirst()
            }
            m.inputWidth = width
            m.inputHeight = height
            m.pixelFormatName = Self.pixelFormatLabel(pixelFormat, isMJPEG: activeFormatIsMJPEG)
        }

        // Detect mode transition to reset interpolation history cleanly
        if settings.interpolation != lastInterpMode {
            lastInterpMode = settings.interpolation
            fallback30to60Timer?.cancel()
            fallback30to60Timer = nil
            hasUniqueHistory = false
            lastUniqueColorIndex = -1
            interpWarmupCount = 0
            pendingReal30to60Texture = nil
            duplicateRunLength = 0
            uniqueRunLength = 0
            opticalFlow.resetHistory()
            slotLock.withLock { state in
                state.phase = .idle
            }
        }

        ensureSourceResources(width: width, height: height)

        // Route based on interpolation mode
        switch settings.interpolation {
        case .off:
            ingestNativeLowLatency(
                pixelBuffer: pixelBuffer,
                pixelFormat: pixelFormat,
                settings: settings,
                arrivalTime: arrivalTime
            )

        case .fps30to60:
            ingest30to60(
                pixelBuffer: pixelBuffer,
                pixelFormat: pixelFormat,
                settings: settings,
                arrivalTime: arrivalTime
            )

        case .fps60to120:
            ingest60to120(
                pixelBuffer: pixelBuffer,
                pixelFormat: pixelFormat,
                settings: settings,
                arrivalTime: arrivalTime
            )
        }
    }

    // MARK: - Mode 1: Native 60fps Ultra-Low-Latency (Zero Extra Buffering)

    private func ingestNativeLowLatency(
        pixelBuffer: CVPixelBuffer,
        pixelFormat: OSType,
        settings: RenderSettingsSnapshot,
        arrivalTime: CFTimeInterval
    ) {
        let slotIdx = colorRingIndex
        colorRingIndex = (colorRingIndex + 1) % colorRing.count
        let targetColorTex = colorRing[slotIdx]

        guard let cb = commandQueue.makeCommandBuffer() else { return }
        cb.label = "ScreenDoor.NativePresent"

        let retainedRefs = RetainedCVTextures(encodeConversion(
            commandBuffer: cb,
            pixelBuffer: pixelBuffer,
            pixelFormat: pixelFormat,
            fullRange: settings.colorRange == .full,
            colorMatrix: settings.colorMatrix,
            destination: targetColorTex
        ))

        // Skip silently until the window's CAMetalLayer is attached and visible
        guard metalLayer != nil else { return }

        // Capture-driven direct presentation on the same command buffer -> ZERO display-link phase lag!
        presentLock.lock()
        let presented = encodeUpscaleAndPresent(
            commandBuffer: cb,
            sourceTexture: targetColorTex,
            settings: settings,
            overrideDrawable: nil,
            isInterpolated: false
        )
        presentLock.unlock()

        if !presented {
            metricsLock.withLock { $0.droppedFrames += 1 }
            return
        }

        cb.addCompletedHandler { [weak self] completedCB in
            _ = retainedRefs // Keep CVMetalTexture references alive until GPU finishes
            guard let self else { return }
            let gpuMs = (completedCB.gpuEndTime - completedCB.gpuStartTime) * 1000.0
            let totalMs = (CACurrentMediaTime() - arrivalTime) * 1000.0
            self.recordPresentationMetrics(gpuMs: gpuMs, interpMs: 0, captureToPresentMs: totalMs, isInterpolated: false, isDuplicate: false)
        }

        cb.commit()
    }

    // MARK: - Mode 2: 30 -> 60 fps MetalFX Frame Interpolation (Duplicate-Aware for Switch HDMI)

    private func ingest30to60(
        pixelBuffer: CVPixelBuffer,
        pixelFormat: OSType,
        settings: RenderSettingsSnapshot,
        arrivalTime: CFTimeInterval
    ) {
        // Ultra-fast 96-point luma probe (~4 microseconds on Apple Silicon unified memory)
        let samples = sampleLumaGrid(pixelBuffer: pixelBuffer, pixelFormat: pixelFormat)
        let diffVsLastUnique = hasUniqueHistory ? meanAbsoluteDiff(samples, lastUniqueLumaSamples) : 255.0
        let diffVsLastFrame = !lastFrameLumaSamples.isEmpty ? meanAbsoluteDiff(samples, lastFrameLumaSamples) : 255.0
        lastFrameLumaSamples = samples

        let isDuplicate = hasUniqueHistory && (diffVsLastUnique < 1.35 || diffVsLastFrame < 1.15)
        let isSceneCut = diffVsLastUnique > 42.0

        // Case A: Duplicate frame arrived (2nd 60Hz slot of Switch's 30fps cadence!)
        if isDuplicate {
            duplicateRunLength += 1
            uniqueRunLength = 0
            fallback30to60Timer?.cancel()
            fallback30to60Timer = nil

            let realTex: MTLTexture?
            if let pending = pendingReal30to60Texture {
                realTex = pending
                pendingReal30to60Texture = nil
            } else if lastUniqueColorIndex >= 0 {
                realTex = colorRing[lastUniqueColorIndex]
            } else {
                realTex = nil
            }

            if let realTex, let cb = commandQueue.makeCommandBuffer() {
                cb.label = "ScreenDoor.30to60.RealSlot"
                presentLock.lock()
                let ok = encodeUpscaleAndPresent(
                    commandBuffer: cb,
                    sourceTexture: realTex,
                    settings: settings,
                    overrideDrawable: nil,
                    isInterpolated: false
                )
                presentLock.unlock()
                if ok {
                    cb.addCompletedHandler { [weak self] completedCB in
                        let gpuMs = (completedCB.gpuEndTime - completedCB.gpuStartTime) * 1000.0
                        let totalMs = (CACurrentMediaTime() - arrivalTime) * 1000.0
                        self?.recordPresentationMetrics(gpuMs: gpuMs, interpMs: 0, captureToPresentMs: totalMs, isInterpolated: false, isDuplicate: true)
                    }
                    cb.commit()
                }
            }
            return
        }

        // Case B: New unique frame arrived!
        duplicateRunLength = 0
        uniqueRunLength += 1
        fallback30to60Timer?.cancel()
        fallback30to60Timer = nil

        // Pick next color ring slot (never overwriting lastUniqueColorIndex!)
        var nextIdx = (colorRingIndex + 1) % colorRing.count
        if nextIdx == lastUniqueColorIndex {
            nextIdx = (nextIdx + 1) % colorRing.count
        }
        colorRingIndex = nextIdx
        let currTex = colorRing[nextIdx]
        let prevTex = (lastUniqueColorIndex >= 0) ? colorRing[lastUniqueColorIndex] : nil

        lastUniqueLumaSamples = samples
        hasUniqueHistory = true
        let prevIdxValid = (prevTex != nil)
        lastUniqueColorIndex = nextIdx

        guard let cb = commandQueue.makeCommandBuffer() else { return }
        cb.label = "ScreenDoor.30to60.UniqueSlot"

        let retainedRefs = RetainedCVTextures(encodeConversion(
            commandBuffer: cb,
            pixelBuffer: pixelBuffer,
            pixelFormat: pixelFormat,
            fullRange: settings.colorRange == .full,
            colorMatrix: settings.colorMatrix,
            destination: currTex
        ))

        // If source is actually running native 60fps (no duplicates for 4+ consecutive frames),
        // pass through directly without forcing double-interp stutter!
        let native60Passthrough = (uniqueRunLength >= 4)

        var textureToShow: MTLTexture = currTex
        var didInterpolate = false

        if !native60Passthrough,
           isFrameInterpolatorSupported,
           let fi = frameInterpolator,
           let prevTex {
            let fiShouldReset = isSceneCut || !prevIdxValid || (interpWarmupCount == 0)
            let flowReady = opticalFlow.encode(
                commandBuffer: cb,
                currentColorTexture: currTex,
                resetHistory: isSceneCut
            )

            if flowReady, let motionTex = opticalFlow.motionTexture, let depthTex = constantDepthTexture {
                let outIdx = interpRingIndex
                interpRingIndex = (interpRingIndex + 1) % interpRing.count
                let interpOut = interpRing[outIdx]

                fi.prevColorTexture = prevTex
                fi.colorTexture = currTex
                fi.motionTexture = motionTex
                fi.depthTexture = depthTex
                fi.outputTexture = interpOut
                fi.motionVectorScaleX = 1.0
                fi.motionVectorScaleY = 1.0
                fi.deltaTime = 1.0 / 30.0
                fi.nearPlane = 0.1
                fi.farPlane = 100.0
                fi.fieldOfView = 60.0
                fi.aspectRatio = Float(sourceWidth) / Float(max(1, sourceHeight))
                if #available(macOS 27.0, *) {
                    fi.worldToViewMatrix = matrix_identity_float4x4
                    fi.viewToClipMatrix = matrix_identity_float4x4
                }
                fi.shouldResetHistory = fiShouldReset
                fi.encode(commandBuffer: cb)

                interpWarmupCount = fiShouldReset ? 1 : (interpWarmupCount + 1)
                if interpWarmupCount >= 3 && !isSceneCut {
                    textureToShow = interpOut
                    didInterpolate = true
                    pendingReal30to60Texture = currTex
                }
            } else {
                interpWarmupCount = 0
            }
        } else {
            // Prime optical flow pyramid in background so transition back to 30fps is instant
            _ = opticalFlow.encode(commandBuffer: cb, currentColorTexture: currTex, resetHistory: true)
            interpWarmupCount = 0
            pendingReal30to60Texture = nil
        }

        guard metalLayer != nil else { return }

        presentLock.lock()
        let ok = encodeUpscaleAndPresent(
            commandBuffer: cb,
            sourceTexture: textureToShow,
            settings: settings,
            overrideDrawable: nil,
            isInterpolated: didInterpolate
        )
        presentLock.unlock()

        if !ok {
            metricsLock.withLock { $0.droppedFrames += 1 }
            return
        }

        // If we showed an interpolated frame and the capture card happens to run at 30Hz (no duplicate arrives),
        // schedule a 16.5ms fallback to present the real frame `currTex` halfway to the next 30Hz frame!
        if didInterpolate {
            let work = DispatchWorkItem { [weak self] in
                guard let self, let pending = self.pendingReal30to60Texture else { return }
                self.pendingReal30to60Texture = nil
                guard let s = self.appState?.currentRenderSettings(),
                      s.interpolation == .fps30to60,
                      let fbCB = self.commandQueue.makeCommandBuffer() else { return }
                fbCB.label = "ScreenDoor.30to60.TimerRealSlot"
                self.presentLock.lock()
                let presentOK = self.encodeUpscaleAndPresent(
                    commandBuffer: fbCB,
                    sourceTexture: pending,
                    settings: s,
                    overrideDrawable: nil,
                    isInterpolated: false
                )
                self.presentLock.unlock()
                if presentOK {
                    fbCB.addCompletedHandler { [weak self] completed in
                        let gpuMs = (completed.gpuEndTime - completed.gpuStartTime) * 1000.0
                        self?.recordPresentationMetrics(gpuMs: gpuMs, interpMs: 0, captureToPresentMs: gpuMs, isInterpolated: false, isDuplicate: false)
                    }
                    fbCB.commit()
                }
            }
            fallback30to60Timer = work
            ingestQueue.asyncAfter(deadline: .now() + .milliseconds(16), execute: work)
        }

        cb.addCompletedHandler { [weak self] completedCB in
            _ = retainedRefs
            guard let self else { return }
            let gpuMs = (completedCB.gpuEndTime - completedCB.gpuStartTime) * 1000.0
            let totalMs = (CACurrentMediaTime() - arrivalTime) * 1000.0
            self.recordPresentationMetrics(
                gpuMs: gpuMs,
                interpMs: didInterpolate ? max(0, gpuMs - 1.5) : 0,
                captureToPresentMs: totalMs,
                isInterpolated: didInterpolate,
                isDuplicate: false
            )
        }

        cb.commit()
    }

    // MARK: - Mode 3: 60 -> 120 fps MetalFX Frame Interpolation (Driven by 120Hz CAMetalDisplayLink)

    private func ingest60to120(
        pixelBuffer: CVPixelBuffer,
        pixelFormat: OSType,
        settings: RenderSettingsSnapshot,
        arrivalTime: CFTimeInterval
    ) {
        let samples = sampleLumaGrid(pixelBuffer: pixelBuffer, pixelFormat: pixelFormat)
        let diff = hasUniqueHistory ? meanAbsoluteDiff(samples, lastUniqueLumaSamples) : 255.0
        let isSceneCut = diff > 45.0
        lastUniqueLumaSamples = samples
        hasUniqueHistory = true

        let prevIdx = lastUniqueColorIndex
        let currIdx = colorRingIndex
        colorRingIndex = (colorRingIndex + 1) % colorRing.count
        lastUniqueColorIndex = currIdx

        let currTex = colorRing[currIdx]
        let prevTex = (prevIdx >= 0 && prevIdx != currIdx) ? colorRing[prevIdx] : nil

        guard let cb = commandQueue.makeCommandBuffer() else { return }
        cb.label = "ScreenDoor.60to120.ComputeInterp"

        let retainedRefs = RetainedCVTextures(encodeConversion(
            commandBuffer: cb,
            pixelBuffer: pixelBuffer,
            pixelFormat: pixelFormat,
            fullRange: settings.colorRange == .full,
            colorMatrix: settings.colorMatrix,
            destination: currTex
        ))

        var interpTexOut: MTLTexture? = nil

        if isFrameInterpolatorSupported, let fi = frameInterpolator, let prevTex {
            let fiShouldReset = isSceneCut || (interpWarmupCount == 0)
            let flowReady = opticalFlow.encode(
                commandBuffer: cb,
                currentColorTexture: currTex,
                resetHistory: isSceneCut
            )
            if flowReady, let motionTex = opticalFlow.motionTexture, let depthTex = constantDepthTexture {
                let outIdx = interpRingIndex
                interpRingIndex = (interpRingIndex + 1) % interpRing.count
                let interpOut = interpRing[outIdx]

                fi.prevColorTexture = prevTex
                fi.colorTexture = currTex
                fi.motionTexture = motionTex
                fi.depthTexture = depthTex
                fi.outputTexture = interpOut
                fi.motionVectorScaleX = 1.0
                fi.motionVectorScaleY = 1.0
                fi.deltaTime = 1.0 / 60.0
                fi.nearPlane = 0.1
                fi.farPlane = 100.0
                fi.fieldOfView = 60.0
                fi.aspectRatio = Float(sourceWidth) / Float(max(1, sourceHeight))
                if #available(macOS 27.0, *) {
                    fi.worldToViewMatrix = matrix_identity_float4x4
                    fi.viewToClipMatrix = matrix_identity_float4x4
                }
                fi.shouldResetHistory = fiShouldReset
                fi.encode(commandBuffer: cb)

                interpWarmupCount = fiShouldReset ? 1 : (interpWarmupCount + 1)
                if interpWarmupCount >= 3 && !isSceneCut {
                    interpTexOut = interpOut
                }
            }
        } else {
            _ = opticalFlow.encode(commandBuffer: cb, currentColorTexture: currTex, resetHistory: true)
            interpWarmupCount = 0
        }

        cb.addCompletedHandler { [weak self] completedCB in
            _ = retainedRefs
            let gpuMs = (completedCB.gpuEndTime - completedCB.gpuStartTime) * 1000.0
            self?.metricsLock.withLock { m in
                m.interpMs = m.interpMs * 0.85 + gpuMs * 0.15
                m.captureToPresentMs = m.captureToPresentMs * 0.85 + ((CACurrentMediaTime() - arrivalTime) * 1000.0) * 0.15
            }
        }

        // Commit on the shared FIFO commandQueue BEFORE publishing the slot —
        // any display-link presentation command buffer committed afterwards automatically
        // waits on the GPU for interpTexOut & currTex to be ready with ZERO CPU stalls!
        cb.commit()

        slotLock.withLockUnchecked { state in
            state.generation &+= 1
            state.sourceWidth = sourceWidth
            state.sourceHeight = sourceHeight
            state.realTexture = currTex
            if let interpTexOut {
                state.interpTexture = interpTexOut
                state.phase = .showInterpolated
            } else {
                state.interpTexture = nil
                state.phase = .showReal
            }
        }
    }

    /// Called by `CAMetalDisplayLink` at 120Hz when `interpolationMode == .fps60to120`.
    func presentFromDisplayLink(drawable: CAMetalDrawable) {
        guard let settings = appState?.currentRenderSettings(),
              settings.interpolation == .fps60to120 else { return }

        let pick: (texture: MTLTexture, isInterpolated: Bool)? = slotLock.withLockUnchecked { state in
            switch state.phase {
            case .showInterpolated:
                state.phase = .showReal
                if let tex = state.interpTexture {
                    return (tex, true)
                } else if let real = state.realTexture {
                    state.phase = .idle
                    return (real, false)
                }
                return nil

            case .showReal:
                state.phase = .idle
                if let real = state.realTexture {
                    return (real, false)
                }
                return nil

            case .idle:
                // Hold last real frame cleanly to keep ProMotion locked at 120Hz without tearing
                if let real = state.realTexture {
                    return (real, false)
                }
                return nil
            }
        }

        guard let (tex, isInterp) = pick,
              let cb = commandQueue.makeCommandBuffer() else { return }
        cb.label = isInterp ? "ScreenDoor.120Hz.InterpPresent" : "ScreenDoor.120Hz.RealPresent"

        presentLock.lock()
        let ok = encodeUpscaleAndPresent(
            commandBuffer: cb,
            sourceTexture: tex,
            settings: settings,
            overrideDrawable: drawable,
            isInterpolated: isInterp
        )
        presentLock.unlock()

        if !ok { return }

        cb.addCompletedHandler { [weak self] completedCB in
            guard let self else { return }
            let gpuMs = (completedCB.gpuEndTime - completedCB.gpuStartTime) * 1000.0
            self.recordPresentationMetrics(gpuMs: gpuMs, interpMs: nil, captureToPresentMs: nil, isInterpolated: isInterp, isDuplicate: false)
        }
        cb.commit()
    }

    // MARK: - Zero-Copy YCbCr -> BGRA Encoding

    private func encodeConversion(
        commandBuffer: MTLCommandBuffer,
        pixelBuffer: CVPixelBuffer,
        pixelFormat: OSType,
        fullRange: Bool,
        colorMatrix: ColorMatrixMode,
        destination: MTLTexture
    ) -> [CVMetalTexture] {
        guard let cache = textureCache else { return [] }
        let width = destination.width
        let height = destination.height
        let matrixCode: UInt32 = (colorMatrix == .bt601) ? 1 : 0

        switch pixelFormat {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
             kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
            var yRef: CVMetalTexture?
            var cbcrRef: CVMetalTexture?
            let stY = CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pixelBuffer, nil, .r8Unorm, width, height, 0, &yRef
            )
            let stC = CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pixelBuffer, nil, .rg8Unorm, width / 2, height / 2, 1, &cbcrRef
            )
            guard stY == kCVReturnSuccess, stC == kCVReturnSuccess,
                  let yRef, let cbcrRef,
                  let yTex = CVMetalTextureGetTexture(yRef),
                  let cbcrTex = CVMetalTextureGetTexture(cbcrRef),
                  let enc = commandBuffer.makeComputeCommandEncoder() else {
                return []
            }
            let effectiveFull = fullRange || (pixelFormat == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)
            var uniforms = ColorConversionUniforms(fullRange: effectiveFull ? 1 : 0, packedOrder: 0, colorMatrix: matrixCode)
            enc.label = "ScreenDoor.ConvertNV12"
            enc.setComputePipelineState(convertNV12PSO)
            enc.setTexture(yTex, index: 0)
            enc.setTexture(cbcrTex, index: 1)
            enc.setTexture(destination, index: 2)
            enc.setBytes(&uniforms, length: MemoryLayout<ColorConversionUniforms>.stride, index: 0)
            dispatch2D(encoder: enc, pipeline: convertNV12PSO, width: width, height: height)
            enc.endEncoding()
            return [yRef, cbcrRef]

        case kCVPixelFormatType_422YpCbCr8_yuvs,
             kCVPixelFormatType_422YpCbCr8:
            // Packed 4:2:2 wrapped as half-width rgba8Unorm: each texel holds 2 pixels!
            var packedRef: CVMetalTexture?
            let st = CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pixelBuffer, nil, .rgba8Unorm, width / 2, height, 0, &packedRef
            )
            guard st == kCVReturnSuccess,
                  let packedRef,
                  let packedTex = CVMetalTextureGetTexture(packedRef),
                  let enc = commandBuffer.makeComputeCommandEncoder() else {
                return []
            }
            let packedOrder: UInt32 = (pixelFormat == kCVPixelFormatType_422YpCbCr8_yuvs) ? 0 : 1
            var uniforms = ColorConversionUniforms(fullRange: fullRange ? 1 : 0, packedOrder: packedOrder, colorMatrix: matrixCode)
            enc.label = "ScreenDoor.ConvertYUY2"
            enc.setComputePipelineState(convertYUY2PSO)
            enc.setTexture(packedTex, index: 0)
            enc.setTexture(destination, index: 1)
            enc.setBytes(&uniforms, length: MemoryLayout<ColorConversionUniforms>.stride, index: 0)
            dispatch2D(encoder: enc, pipeline: convertYUY2PSO, width: width, height: height)
            enc.endEncoding()
            return [packedRef]

        case kCVPixelFormatType_32BGRA:
            var bgraRef: CVMetalTexture?
            let st = CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pixelBuffer, nil, .bgra8Unorm, width, height, 0, &bgraRef
            )
            guard st == kCVReturnSuccess,
                  let bgraRef,
                  let bgraTex = CVMetalTextureGetTexture(bgraRef),
                  let blit = commandBuffer.makeBlitCommandEncoder() else {
                return []
            }
            blit.label = "ScreenDoor.CopyBGRA"
            blit.copy(
                from: bgraTex,
                sourceSlice: 0, sourceLevel: 0,
                sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
                sourceSize: MTLSize(width: width, height: height, depth: 1),
                to: destination,
                destinationSlice: 0, destinationLevel: 0,
                destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
            )
            blit.endEncoding()
            return [bgraRef]

        default:
            return []
        }
    }

    // MARK: - MetalFX Spatial Upscaling + Aspect-Fit Drawable Presentation

    /// Must be called with `presentLock` held.
    private func encodeUpscaleAndPresent(
        commandBuffer: MTLCommandBuffer,
        sourceTexture: MTLTexture,
        settings: RenderSettingsSnapshot,
        overrideDrawable: CAMetalDrawable?,
        isInterpolated: Bool
    ) -> Bool {
        guard let layer = metalLayer else { return false }
        let drawable: CAMetalDrawable?
        if let overrideDrawable {
            drawable = overrideDrawable
        } else {
            drawable = layer.nextDrawable()
        }
        guard let drawable else { return false }

        var presentTexture = sourceTexture
        let srcW = sourceTexture.width
        let srcH = sourceTexture.height

        // Apply MetalFX Spatial Upscaling (1440p / 4K) if enabled
        if settings.upscaling != .off,
           isSpatialScalerSupported,
           let targetDims = settings.upscaling.outputDimensions,
           targetDims.width > srcW || targetDims.height > srcH {
            ensureSpatialScaler(inputWidth: srcW, inputHeight: srcH, mode: settings.upscaling)
            if let scaler = spatialScaler, let outTex = upscaledTexture {
                scaler.colorTexture = sourceTexture
                scaler.outputTexture = outTex
                scaler.inputContentWidth = srcW
                scaler.inputContentHeight = srcH
                scaler.encode(commandBuffer: commandBuffer)
                presentTexture = outTex
            }
        }

        // Aspect-fit into the current window drawable (pure black letterbox/pillarbox)
        let drawW = Float(drawable.texture.width)
        let drawH = Float(drawable.texture.height)
        let videoAspect = Float(srcW) / Float(max(1, srcH))
        let viewAspect = drawW / max(1.0, drawH)

        let scaleX: Float
        let scaleY: Float
        if viewAspect > videoAspect {
            scaleX = videoAspect / viewAspect
            scaleY = 1.0
        } else {
            scaleX = 1.0
            scaleY = viewAspect / videoAspect
        }

        let rpDesc = MTLRenderPassDescriptor()
        rpDesc.colorAttachments[0].texture = drawable.texture
        rpDesc.colorAttachments[0].loadAction = .clear
        rpDesc.colorAttachments[0].clearColor = MTLClearColor(red: 0, green: 0, blue: 0, alpha: 1)
        rpDesc.colorAttachments[0].storeAction = .store

        guard let rce = commandBuffer.makeRenderCommandEncoder(descriptor: rpDesc) else {
            return false
        }
        rce.label = "ScreenDoor.PresentPass"
        rce.setRenderPipelineState(presentPSO)
        var uniforms = PresentUniforms(
            scale: SIMD2<Float>(scaleX, scaleY),
            sharpness: settings.sharpness
        )
        rce.setVertexBytes(&uniforms, length: MemoryLayout<PresentUniforms>.stride, index: 0)
        rce.setFragmentBytes(&uniforms, length: MemoryLayout<PresentUniforms>.stride, index: 0)
        rce.setFragmentTexture(presentTexture, index: 0)
        rce.drawPrimitives(type: .triangleStrip, vertexStart: 0, vertexCount: 4)
        rce.endEncoding()

        commandBuffer.present(drawable)

        let outW = presentTexture.width
        let outH = presentTexture.height
        metricsLock.withLock { m in
            m.outputWidth = outW
            m.outputHeight = outH
        }
        return true
    }

    // MARK: - Resource Management

    private func ensureSourceResources(width: Int, height: Int) {
        if width == sourceWidth && height == sourceHeight && !colorRing.isEmpty {
            return
        }

        sourceWidth = width
        sourceHeight = height
        hasUniqueHistory = false
        lastUniqueColorIndex = -1
        interpWarmupCount = 0
        pendingReal30to60Texture = nil

        let mvW = max(64, width / 4)
        let mvH = max(36, height / 4)

        // Create MTLFXFrameInterpolator for this input resolution
        var colorUsage: MTLTextureUsage = [.shaderRead, .shaderWrite, .renderTarget]
        var outputUsage: MTLTextureUsage = [.shaderRead, .shaderWrite, .renderTarget]
        var depthUsage: MTLTextureUsage = [.shaderRead]
        var motionUsage: MTLTextureUsage = [.shaderRead]

        if isFrameInterpolatorSupported {
            let fiDesc = MTLFXFrameInterpolatorDescriptor()
            fiDesc.inputWidth = mvW
            fiDesc.inputHeight = mvH
            fiDesc.outputWidth = width
            fiDesc.outputHeight = height
            fiDesc.colorTextureFormat = .bgra8Unorm
            fiDesc.outputTextureFormat = .bgra8Unorm
            fiDesc.depthTextureFormat = .r32Float
            fiDesc.motionTextureFormat = .rg16Float

            if let fi = fiDesc.makeFrameInterpolator(device: device) {
                frameInterpolator = fi
                colorUsage.formUnion(fi.colorTextureUsage)
                outputUsage.formUnion(fi.outputTextureUsage)
                depthUsage.formUnion(fi.depthTextureUsage)
                motionUsage.formUnion(fi.motionTextureUsage)
            } else {
                frameInterpolator = nil
            }
        }

        // Triple-buffered color & interpolated textures (private storage for max Apple Silicon TBDR speed)
        let colorDesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false
        )
        colorDesc.usage = colorUsage
        colorDesc.storageMode = .private

        let interpDesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false
        )
        interpDesc.usage = outputUsage.union([.shaderRead])
        interpDesc.storageMode = .private

        colorRing = (0..<3).compactMap { _ in device.makeTexture(descriptor: colorDesc) }
        interpRing = (0..<3).compactMap { _ in device.makeTexture(descriptor: interpDesc) }
        colorRingIndex = 0
        interpRingIndex = 0

        // Optical flow pyramids sized to quarter-res (mvW x mvH)
        opticalFlow.ensureSize(sourceWidth: width, sourceHeight: height, extraMotionUsage: motionUsage)

        // Constant uniform depth texture (0.5) for 2D video frame interpolation
        let depthSharedDesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .r32Float, width: mvW, height: mvH, mipmapped: false
        )
        depthSharedDesc.usage = [.shaderRead]
        depthSharedDesc.storageMode = .shared
        let depthPrivDesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .r32Float, width: mvW, height: mvH, mipmapped: false
        )
        depthPrivDesc.usage = depthUsage
        depthPrivDesc.storageMode = .private

        if let staging = device.makeTexture(descriptor: depthSharedDesc),
           let priv = device.makeTexture(descriptor: depthPrivDesc),
           let cb = commandQueue.makeCommandBuffer(),
           let blit = cb.makeBlitCommandEncoder() {
            let values = [Float](repeating: 0.5, count: mvW * mvH)
            staging.replace(
                region: MTLRegionMake2D(0, 0, mvW, mvH),
                mipmapLevel: 0,
                withBytes: values,
                bytesPerRow: mvW * MemoryLayout<Float>.stride
            )
            blit.copy(
                from: staging, sourceSlice: 0, sourceLevel: 0,
                sourceOrigin: MTLOrigin(x: 0, y: 0, z: 0),
                sourceSize: MTLSize(width: mvW, height: mvH, depth: 1),
                to: priv, destinationSlice: 0, destinationLevel: 0,
                destinationOrigin: MTLOrigin(x: 0, y: 0, z: 0)
            )
            blit.endEncoding()
            cb.commit()
            constantDepthTexture = priv
        }

        // Invalidate spatial scaler if source dimensions changed
        presentLock.withLock {
            spatialScaler = nil
            spatialScalerMode = .off
            upscaledTexture = nil
        }
    }

    /// Must be called with `presentLock` held.
    private func ensureSpatialScaler(inputWidth: Int, inputHeight: Int, mode: UpscalingMode) {
        guard let dims = mode.outputDimensions else { return }
        if spatialScaler != nil,
           spatialScalerMode == mode,
           spatialScaler?.inputWidth == inputWidth,
           spatialScaler?.inputHeight == inputHeight {
            return
        }

        let desc = MTLFXSpatialScalerDescriptor()
        desc.inputWidth = inputWidth
        desc.inputHeight = inputHeight
        desc.outputWidth = dims.width
        desc.outputHeight = dims.height
        desc.colorTextureFormat = .bgra8Unorm
        desc.outputTextureFormat = .bgra8Unorm
        desc.colorProcessingMode = .perceptual

        guard let scaler = desc.makeSpatialScaler(device: device) else {
            spatialScaler = nil
            upscaledTexture = nil
            return
        }

        let outDesc = MTLTextureDescriptor.texture2DDescriptor(
            pixelFormat: .bgra8Unorm, width: dims.width, height: dims.height, mipmapped: false
        )
        outDesc.usage = scaler.outputTextureUsage.union([.shaderRead])
        outDesc.storageMode = .private

        spatialScaler = scaler
        spatialScalerMode = mode
        upscaledTexture = device.makeTexture(descriptor: outDesc)
    }

    // MARK: - Instant 96-Point Unified Memory Luma Sampler (~4 microseconds, zero GPU stall)

    private func sampleLumaGrid(pixelBuffer: CVPixelBuffer, pixelFormat: OSType) -> [UInt8] {
        var out = [UInt8](repeating: 0, count: 96)
        guard CVPixelBufferLockBaseAddress(pixelBuffer, .readOnly) == kCVReturnSuccess else {
            return out
        }
        defer { CVPixelBufferUnlockBaseAddress(pixelBuffer, .readOnly) }

        let w = CVPixelBufferGetWidth(pixelBuffer)
        let h = CVPixelBufferGetHeight(pixelBuffer)
        let isPlanar = CVPixelBufferIsPlanar(pixelBuffer)
        guard let base = isPlanar
            ? CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 0)
            : CVPixelBufferGetBaseAddress(pixelBuffer) else {
            return out
        }
        let bytesPerRow = isPlanar
            ? CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 0)
            : CVPixelBufferGetBytesPerRow(pixelBuffer)
        let ptr = base.assumingMemoryBound(to: UInt8.self)

        let strideBytes: Int
        let byteOffset: Int
        switch pixelFormat {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
             kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
            strideBytes = 1; byteOffset = 0
        case kCVPixelFormatType_422YpCbCr8_yuvs:
            strideBytes = 2; byteOffset = 0
        case kCVPixelFormatType_422YpCbCr8:
            strideBytes = 2; byteOffset = 1
        case kCVPixelFormatType_32BGRA:
            strideBytes = 4; byteOffset = 1 // Green channel ≈ luma
        default:
            return out
        }

        // Sample 12x8 grid across the middle 80% of the screen (avoids outer HUD edges)
        var idx = 0
        for gy in 0..<8 {
            let y = (h * (gy + 1)) / 9
            let rowStart = y * bytesPerRow
            for gx in 0..<12 {
                let x = (w * (gx + 1)) / 13
                out[idx] = ptr[rowStart + x * strideBytes + byteOffset]
                idx += 1
            }
        }
        return out
    }

    private func meanAbsoluteDiff(_ a: [UInt8], _ b: [UInt8]) -> Double {
        guard a.count == b.count, !a.isEmpty else { return 255.0 }
        var sum = 0
        for i in 0..<a.count {
            sum += abs(Int(a[i]) - Int(b[i]))
        }
        return Double(sum) / Double(a.count)
    }

    // MARK: - Telemetry Snapshot

    private func recordPresentationMetrics(
        gpuMs: Double,
        interpMs: Double?,
        captureToPresentMs: Double?,
        isInterpolated: Bool,
        isDuplicate: Bool
    ) {
        let now = CACurrentMediaTime()
        metricsLock.withLock { m in
            m.displayTimestamps.append(now)
            let cutoff = now - 1.0
            while let first = m.displayTimestamps.first, first < cutoff {
                m.displayTimestamps.removeFirst()
            }
            if m.lastDisplayTick > 0 {
                let dtMs = (now - m.lastDisplayTick) * 1000.0
                if dtMs > 0.5 && dtMs < 200.0 {
                    m.recentFrameTimesMs.append(dtMs)
                    if m.recentFrameTimesMs.count > 60 {
                        m.recentFrameTimesMs.removeFirst(m.recentFrameTimesMs.count - 60)
                    }
                }
            }
            m.lastDisplayTick = now

            if gpuMs > 0 && gpuMs < 100 {
                m.gpuTotalMs = m.gpuTotalMs == 0 ? gpuMs : (m.gpuTotalMs * 0.85 + gpuMs * 0.15)
            }
            if let interpMs {
                m.interpMs = m.interpMs * 0.85 + interpMs * 0.15
            }
            if let captureToPresentMs, captureToPresentMs > 0 && captureToPresentMs < 200 {
                m.captureToPresentMs = m.captureToPresentMs == 0
                    ? captureToPresentMs
                    : (m.captureToPresentMs * 0.85 + captureToPresentMs * 0.15)
            }
            m.interpolatedActive = isInterpolated
            m.duplicateDetected = isDuplicate
        }
    }

    func snapshotTelemetry() -> TelemetrySnapshot {
        let now = CACurrentMediaTime()
        return metricsLock.withLock { m in
            let cutoff = now - 1.0
            let capFPS = Double(m.captureTimestamps.count(where: { $0 >= cutoff }))
            let dispFPS = Double(m.displayTimestamps.count(where: { $0 >= cutoff }))
            return TelemetrySnapshot(
                captureFPS: capFPS,
                displayFPS: dispFPS,
                gpuTotalMs: m.gpuTotalMs,
                interpMs: m.interpMs,
                upscaleMs: m.upscaleMs,
                captureToPresentMs: m.captureToPresentMs,
                droppedFrames: m.droppedFrames,
                inputWidth: m.inputWidth,
                inputHeight: m.inputHeight,
                outputWidth: m.outputWidth,
                outputHeight: m.outputHeight,
                pixelFormatName: m.pixelFormatName,
                duplicateDetected: m.duplicateDetected,
                interpolatedFrameActive: m.interpolatedActive,
                displayRefreshHz: m.displayRefreshHz,
                recentFrameTimesMs: m.recentFrameTimesMs
            )
        }
    }

    // MARK: - Helpers

    private func dispatch2D(
        encoder: MTLComputeCommandEncoder,
        pipeline: MTLComputePipelineState,
        width: Int,
        height: Int
    ) {
        let tw = min(16, pipeline.threadExecutionWidth)
        let th = max(1, min(16, pipeline.maxTotalThreadsPerThreadgroup / tw))
        encoder.dispatchThreads(
            MTLSize(width: width, height: height, depth: 1),
            threadsPerThreadgroup: MTLSize(width: tw, height: th, depth: 1)
        )
    }

    private static func pixelFormatLabel(_ fmt: OSType, isMJPEG: Bool) -> String {
        switch fmt {
        case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange: return isMJPEG ? "NV12 (MJPEG)" : "NV12"
        case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:  return isMJPEG ? "NV12 Full (MJPEG)" : "NV12 Full"
        case kCVPixelFormatType_422YpCbCr8_yuvs:              return "YUY2 4:2:2"
        case kCVPixelFormatType_422YpCbCr8:                   return "UYVY 4:2:2"
        case kCVPixelFormatType_32BGRA:                       return "BGRA"
        default: return "YUV"
        }
    }
}
