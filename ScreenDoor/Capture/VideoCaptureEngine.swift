import Foundation
import AVFoundation
import CoreMedia
import CoreVideo

/// Ultra-low-latency UVC USB capture engine.
/// Delivers zero-copy IOSurface-backed `CVPixelBuffer` frames directly onto `MetalRenderer.ingestQueue`.
final class VideoCaptureEngine: NSObject, AVCaptureVideoDataOutputSampleBufferDelegate, @unchecked Sendable {
    private let renderer: MetalRenderer
    private weak var appState: AppState?
    private let sessionQueue = DispatchQueue(label: "com.screendoor.videoSession", qos: .userInitiated)
    private let session = AVCaptureSession()
    private var currentInput: AVCaptureDeviceInput?
    private var videoOutput: AVCaptureVideoDataOutput?
    private var activeDevice: AVCaptureDevice?
    private var activeSelectedFormat: SelectedFormat?
    private var isPausedForTestPattern = false
    private var observers: [NSObjectProtocol] = []

    init(renderer: MetalRenderer, appState: AppState) {
        self.renderer = renderer
        self.appState = appState
        super.init()
        observeHotPlug()
    }

    deinit {
        for obs in observers {
            NotificationCenter.default.removeObserver(obs)
        }
        session.stopRunning()
    }

    func start() {
        Task {
            let granted = await ensureCameraPermission()
            guard granted else {
                await MainActor.run {
                    self.appState?.captureStatusMessage = "Camera permission required to read USB capture card. Grant access in System Settings → Privacy & Security → Camera."
                    self.appState?.isReceivingSignal = false
                }
                return
            }
            refreshDevicesAndStart(autoSelectExternal: true)
        }
    }

    func setPausedForTestPattern(_ paused: Bool) {
        sessionQueue.async { [weak self] in
            guard let self else { return }
            self.isPausedForTestPattern = paused
            if paused {
                if self.session.isRunning {
                    self.session.stopRunning()
                }
            } else {
                if !self.session.isRunning, self.currentInput != nil {
                    self.session.startRunning()
                    self.enforceActiveFormatAndFrameRate()
                }
            }
        }
    }

    func reconfigureFromState() {
        Task { @MainActor [weak self] in
            guard let self, let state = self.appState else { return }
            let selectedID = state.selectedVideoDeviceID
            let pixelPref = state.preferredPixelFormat
            let paused = state.isTestPatternActive
            self.sessionQueue.async {
                self.isPausedForTestPattern = paused
                self.configureSession(deviceID: selectedID, pixelFormatPref: pixelPref)
            }
        }
    }

    func refreshDevicesAndStart(autoSelectExternal: Bool = false) {
        let discovery = AVCaptureDevice.DiscoverySession(
            deviceTypes: [.external, .builtInWideAngleCamera, .continuityCamera],
            mediaType: .video,
            position: .unspecified
        )

        // Prioritize external UVC capture cards first
        let sorted = discovery.devices.sorted { lhs, rhs in
            let lExt = lhs.deviceType == .external
            let rExt = rhs.deviceType == .external
            if lExt != rExt { return lExt }
            return lhs.localizedName.localizedCaseInsensitiveCompare(rhs.localizedName) == .orderedAscending
        }

        let infos = sorted.map { dev in
            CaptureDeviceInfo(
                id: dev.uniqueID,
                name: dev.localizedName,
                isExternal: dev.deviceType == .external
            )
        }

        Task { @MainActor [weak self] in
            guard let self, let state = self.appState else { return }
            state.availableVideoDevices = infos

            let currentStillExists = infos.contains { $0.id == state.selectedVideoDeviceID }
            if !currentStillExists || (autoSelectExternal && state.selectedVideoDeviceID == nil) {
                if let external = infos.first(where: { $0.isExternal }) {
                    state.selectedVideoDeviceID = external.id
                } else {
                    state.selectedVideoDeviceID = infos.first?.id
                }
            } else if autoSelectExternal,
                      let external = infos.first(where: { $0.isExternal }),
                      let current = infos.first(where: { $0.id == state.selectedVideoDeviceID }),
                      !current.isExternal {
                // Auto-switch to newly plugged in USB capture card
                state.selectedVideoDeviceID = external.id
            }

            let chosenID = state.selectedVideoDeviceID
            let pref = state.preferredPixelFormat
            let paused = state.isTestPatternActive
            self.sessionQueue.async {
                self.isPausedForTestPattern = paused
                self.configureSession(deviceID: chosenID, pixelFormatPref: pref)
            }
        }
    }

    // MARK: - Session Configuration

    private func configureSession(deviceID: String?, pixelFormatPref: CapturePixelFormatPreference) {
        if session.isRunning {
            session.stopRunning()
        }

        guard let deviceID,
              let device = AVCaptureDevice(uniqueID: deviceID) else {
            Task { @MainActor [weak self] in
                self?.appState?.captureStatusMessage = "No USB capture card detected. Plug in your HDMI capture card or press T for Test Pattern."
                self?.appState?.isReceivingSignal = false
            }
            return
        }

        do {
            session.beginConfiguration()

            if let oldInput = currentInput {
                session.removeInput(oldInput)
                currentInput = nil
            }
            if let oldOutput = videoOutput {
                session.removeOutput(oldOutput)
                videoOutput = nil
            }

            let input = try AVCaptureDeviceInput(device: device)
            guard session.canAddInput(input) else {
                session.commitConfiguration()
                return
            }
            session.addInput(input)
            currentInput = input

            let output = AVCaptureVideoDataOutput()
            output.alwaysDiscardsLateVideoFrames = true // Critical: never queue stale frames!

            // Pick best uncompressed 1080p @ 60fps format for lowest possible latency
            let chosen = selectBestFormat(for: device, preference: pixelFormatPref)

            // Match native pixel format so AVFoundation skips CPU pixel conversion completely!
            let outputPixelFormat = chosen?.metalZeroCopyPixelFormat ?? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            output.videoSettings = [
                kCVPixelBufferPixelFormatTypeKey as String: outputPixelFormat,
                kCVPixelBufferMetalCompatibilityKey as String: true
            ]

            // Deliver frames directly onto renderer.ingestQueue (zero extra dispatch hop!)
            output.setSampleBufferDelegate(self, queue: renderer.ingestQueue)

            guard session.canAddOutput(output) else {
                session.commitConfiguration()
                return
            }
            session.addOutput(output)
            videoOutput = output

            activeDevice = device
            activeSelectedFormat = chosen

            if let chosen {
                applyFormat(chosen, to: device)
            }

            session.commitConfiguration()
            renderer.setActiveFormatIsMJPEG(chosen?.isDecompressedFromMJPEG ?? false)
            renderer.resetState()

            if !isPausedForTestPattern {
                session.startRunning()
                // macOS AVFoundation UVC DAL resets frame duration during startRunning()
                // on many USB capture cards (e.g. MacroSilicon drops to 20fps unless re-applied!).
                enforceActiveFormatAndFrameRate()
                sessionQueue.asyncAfter(deadline: .now() + .milliseconds(350)) { [weak self] in
                    guard let self, self.session.isRunning, !self.isPausedForTestPattern else { return }
                    self.enforceActiveFormatAndFrameRate()
                }
            }

            let statusName = device.localizedName
            let dimsText: String
            if let chosen {
                dimsText = "\(chosen.width)×\(chosen.height) @ \(Int(chosen.maxFPS.rounded())) fps"
            } else {
                dimsText = "Active"
            }

            Task { @MainActor [weak self] in
                self?.appState?.captureStatusMessage = "\(statusName) — \(dimsText)"
                self?.appState?.isReceivingSignal = true
            }
        } catch {
            session.commitConfiguration()
            let errMsg = error.localizedDescription
            Task { @MainActor [weak self] in
                self?.appState?.captureStatusMessage = "Capture error: \(errMsg)"
                self?.appState?.isReceivingSignal = false
            }
        }
    }

    private func enforceActiveFormatAndFrameRate() {
        guard let device = activeDevice, let chosen = activeSelectedFormat else { return }
        applyFormat(chosen, to: device)
    }

    private func applyFormat(_ chosen: SelectedFormat, to device: AVCaptureDevice) {
        do {
            try device.lockForConfiguration()
            defer { device.unlockForConfiguration() }
            if device.activeFormat != chosen.format {
                device.activeFormat = chosen.format
            }
            // Always use the exact CMTime reported by the device's AVFrameRateRange
            // (e.g. MacroSilicon UVC cards report 1000000/60000240 rather than 1/60).
            device.activeVideoMinFrameDuration = chosen.minDuration
            device.activeVideoMaxFrameDuration = chosen.maxDuration
        } catch {
            // Non-fatal if device was unplugged mid-configuration
        }
    }

    // MARK: - Format Selection

    private struct SelectedFormat {
        let format: AVCaptureDevice.Format
        let width: Int
        let height: Int
        let maxFPS: Double
        let minDuration: CMTime
        let maxDuration: CMTime
        let fourCC: OSType
        let isDecompressedFromMJPEG: Bool

        var metalZeroCopyPixelFormat: OSType {
            switch fourCC {
            case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                 kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                 kCVPixelFormatType_422YpCbCr8_yuvs,
                 kCVPixelFormatType_422YpCbCr8,
                 kCVPixelFormatType_32BGRA:
                return fourCC
            default:
                // e.g. MJPEG -> hardware decode straight to NV12
                return kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            }
        }
    }

    private func selectBestFormat(
        for device: AVCaptureDevice,
        preference: CapturePixelFormatPreference
    ) -> SelectedFormat? {
        var best: SelectedFormat?
        var bestScore = Int.min

        for fmt in device.formats {
            let desc = fmt.formatDescription
            let dims = CMVideoFormatDescriptionGetDimensions(desc)
            let w = Int(dims.width)
            let h = Int(dims.height)
            let fourCC = CMFormatDescriptionGetMediaSubType(desc)

            // macOS CoreMediaIO exposes MJPEG UVC streams as synthetic 420v formats tagged with
            // `com.apple.cmio.format_extension.decompressed_from_format_type` (e.g. 'dmb1').
            // Those undergo JPEG compression + CMIO decompression (which also double-compresses
            // limited-range HDMI luma/chroma on cards like MacroSilicon MS2130!).
            let exts = CMFormatDescriptionGetExtensions(desc) as? [String: Any]
            let isDecompressedFromMJPEG = (exts?["com.apple.cmio.format_extension.decompressed_from_format_type"] != nil)

            guard let bestRange = fmt.videoSupportedFrameRateRanges.max(by: { $0.maxFrameRate < $1.maxFrameRate }) else {
                continue
            }

            var score = 0

            // Strong preference for 1080p (Switch 1 native docked resolution)
            if w == 1920 && h == 1080 {
                score += 100_000
            } else if w == 1280 && h == 720 {
                score += 50_000
            } else if w <= 1920 && h <= 1080 {
                score += (w * h) / 100
            } else {
                // Penalize non-1080p modes (like 1920x1200 or 1440p50) relative to exact 1080p60
                score += 10_000
            }

            // Strong preference for 60fps
            if bestRange.maxFrameRate >= 59.5 {
                score += 50_000
            } else {
                score += Int(bestRange.maxFrameRate * 500)
            }

            // Pixel format scoring
            switch preference {
            case .auto:
                // Always prefer true uncompressed USB streams over CMIO-decompressed MJPEG!
                if !isDecompressedFromMJPEG {
                    score += 25_000
                }
                if fourCC == kCVPixelFormatType_422YpCbCr8_yuvs || fourCC == kCVPixelFormatType_422YpCbCr8 {
                    score += 10_000
                } else if fourCC == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || fourCC == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange {
                    score += 9_000
                } else if fourCC == kCVPixelFormatType_32BGRA {
                    score += 8_000
                }

            case .yuy2:
                if !isDecompressedFromMJPEG {
                    score += 15_000
                }
                if fourCC == kCVPixelFormatType_422YpCbCr8_yuvs {
                    score += 12_000
                } else if fourCC == kCVPixelFormatType_422YpCbCr8 {
                    score += 10_000
                } else if fourCC == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange || fourCC == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange {
                    score += 6_000
                } else if fourCC == kCVPixelFormatType_32BGRA {
                    score += 5_000
                }

            case .nv12:
                if fourCC == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange {
                    score += 12_000
                    if !isDecompressedFromMJPEG { score += 5_000 }
                } else if fourCC == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange {
                    score += 10_000
                    if !isDecompressedFromMJPEG { score += 5_000 }
                } else if fourCC == kCVPixelFormatType_422YpCbCr8_yuvs || fourCC == kCVPixelFormatType_422YpCbCr8 {
                    score += 6_000
                } else if fourCC == kCVPixelFormatType_32BGRA {
                    score += 5_000
                }
            }

            if score > bestScore {
                bestScore = score
                best = SelectedFormat(
                    format: fmt,
                    width: w,
                    height: h,
                    maxFPS: bestRange.maxFrameRate,
                    minDuration: bestRange.minFrameDuration,
                    maxDuration: bestRange.maxFrameDuration,
                    fourCC: fourCC,
                    isDecompressedFromMJPEG: isDecompressedFromMJPEG
                )
            }
        }

        return best
    }

    // MARK: - AVCaptureVideoDataOutputSampleBufferDelegate (runs on renderer.ingestQueue)

    func captureOutput(
        _ output: AVCaptureOutput,
        didOutput sampleBuffer: CMSampleBuffer,
        from connection: AVCaptureConnection
    ) {
        guard let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else { return }
        renderer.ingest(pixelBuffer: pixelBuffer)
    }

    // MARK: - Permissions & Hot-Plug

    private func ensureCameraPermission() async -> Bool {
        switch AVCaptureDevice.authorizationStatus(for: .video) {
        case .authorized:
            return true
        case .notDetermined:
            return await AVCaptureDevice.requestAccess(for: .video)
        default:
            return false
        }
    }

    private func observeHotPlug() {
        let nc = NotificationCenter.default
        let connected = nc.addObserver(
            forName: AVCaptureDevice.wasConnectedNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.refreshDevicesAndStart(autoSelectExternal: true)
        }
        let disconnected = nc.addObserver(
            forName: AVCaptureDevice.wasDisconnectedNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            self?.refreshDevicesAndStart(autoSelectExternal: false)
        }
        observers = [connected, disconnected]
    }
}
