import Foundation
import AVFoundation
import CoreMedia
import os

/// Ultra-low-latency USB capture audio passthrough engine.
/// Reads PCM audio from the USB capture card via `AVCaptureAudioDataOutput` into a
/// lock-free stereo Float32 ring buffer, and plays directly out via `AVAudioEngine`
/// with adaptive drift control (~16–20 ms target buffer, zero long-term latency creep).
final class AudioPassthroughEngine: NSObject, AVCaptureAudioDataOutputSampleBufferDelegate, @unchecked Sendable {
    private weak var appState: AppState?
    private let sessionQueue = DispatchQueue(label: "com.screendoor.audioSession", qos: .userInitiated)
    private let captureQueue = DispatchQueue(label: "com.screendoor.audioCapture", qos: .userInteractive)

    private let captureSession = AVCaptureSession()
    private var currentInput: AVCaptureDeviceInput?
    private var audioOutput: AVCaptureAudioDataOutput?

    private let audioEngine = AVAudioEngine()
    private var sourceNode: AVAudioSourceNode?
    private var isEngineRunning = false
    private var observers: [NSObjectProtocol] = []

    // Lock-protected compact stereo interleaved ring buffer (48kHz stereo Float32)
    private struct RingState {
        let capacityFrames: Int = 16_384
        var buffer: [Float]
        var readIndex: Int = 0
        var writeIndex: Int = 0
        var availableFrames: Int = 0
        var gain: Float = 1.0
        var muted: Bool = false

        init() {
            buffer = [Float](repeating: 0, count: 16_384 * 2)
        }
    }
    private let ringLock = OSAllocatedUnfairLock(initialState: RingState())
    private let targetSampleRate: Double = 48_000.0
    private let maxBufferedFrames = 2_048   // ~42ms ceiling before drift trim
    private let targetBufferedFrames = 768  // ~16ms low-latency target

    init(appState: AppState) {
        self.appState = appState
        super.init()
        observeHotPlug()
    }

    deinit {
        for obs in observers {
            NotificationCenter.default.removeObserver(obs)
        }
        stopAll()
    }

    func start() {
        Task {
            let granted = await ensureMicrophonePermission()
            guard granted else { return }
            refreshDevicesAndStart(autoSelectExternal: true)
        }
    }

    func updateGain(volume: Float, muted: Bool) {
        ringLock.withLock { state in
            state.gain = max(0, min(1.5, volume))
            state.muted = muted
        }
    }

    func reconfigureFromState() {
        Task { @MainActor [weak self] in
            guard let self, let state = self.appState else { return }
            let selectedID = state.selectedAudioDeviceID
            let muted = state.isAudioMuted
            let volume = state.audioVolume
            self.updateGain(volume: volume, muted: muted)
            self.sessionQueue.async {
                self.configureSession(deviceID: selectedID)
            }
        }
    }

    func refreshDevicesAndStart(autoSelectExternal: Bool = false) {
        let discovery = AVCaptureDevice.DiscoverySession(
            deviceTypes: [.external, .microphone],
            mediaType: .audio,
            position: .unspecified
        )

        let sorted = discovery.devices.sorted { lhs, rhs in
            let lExt = Self.isLikelyCaptureAudio(lhs)
            let rExt = Self.isLikelyCaptureAudio(rhs)
            if lExt != rExt { return lExt }
            return lhs.localizedName.localizedCaseInsensitiveCompare(rhs.localizedName) == .orderedAscending
        }

        let infos = sorted.map { dev in
            CaptureDeviceInfo(
                id: dev.uniqueID,
                name: dev.localizedName,
                isExternal: Self.isLikelyCaptureAudio(dev)
            )
        }

        Task { @MainActor [weak self] in
            guard let self, let state = self.appState else { return }
            state.availableAudioDevices = infos

            let currentStillExists = infos.contains { $0.id == state.selectedAudioDeviceID }
            if !currentStillExists || (autoSelectExternal && state.selectedAudioDeviceID == nil) {
                // Only auto-select external USB capture audio (never auto-feedback built-in Mac mic!)
                state.selectedAudioDeviceID = infos.first(where: { $0.isExternal })?.id
            } else if autoSelectExternal,
                      let ext = infos.first(where: { $0.isExternal }),
                      state.selectedAudioDeviceID == nil {
                state.selectedAudioDeviceID = ext.id
            }

            let chosenID = state.selectedAudioDeviceID
            self.updateGain(volume: state.audioVolume, muted: state.isAudioMuted)
            self.sessionQueue.async {
                self.configureSession(deviceID: chosenID)
            }
        }
    }

    private static func isLikelyCaptureAudio(_ device: AVCaptureDevice) -> Bool {
        if device.deviceType == .external { return true }
        let lower = (device.localizedName + " " + device.uniqueID).lowercased()
        return lower.contains("usb") || lower.contains("macrosilicon") || lower.contains("hdmi") || lower.contains("capture")
    }

    // MARK: - Session & Output Engine Setup

    private func configureSession(deviceID: String?) {
        if captureSession.isRunning {
            captureSession.stopRunning()
        }

        guard let deviceID, let device = AVCaptureDevice(uniqueID: deviceID) else {
            stopAudioEngine()
            return
        }

        do {
            captureSession.beginConfiguration()
            if let oldIn = currentInput {
                captureSession.removeInput(oldIn)
                currentInput = nil
            }
            if let oldOut = audioOutput {
                captureSession.removeOutput(oldOut)
                audioOutput = nil
            }

            let input = try AVCaptureDeviceInput(device: device)
            guard captureSession.canAddInput(input) else {
                captureSession.commitConfiguration()
                return
            }
            captureSession.addInput(input)
            currentInput = input

            let output = AVCaptureAudioDataOutput()
            output.audioSettings = [
                AVFormatIDKey: kAudioFormatLinearPCM,
                AVSampleRateKey: targetSampleRate,
                AVNumberOfChannelsKey: 2,
                AVLinearPCMBitDepthKey: 32,
                AVLinearPCMIsFloatKey: true,
                AVLinearPCMIsNonInterleaved: false
            ]
            output.setSampleBufferDelegate(self, queue: captureQueue)

            guard captureSession.canAddOutput(output) else {
                captureSession.commitConfiguration()
                return
            }
            captureSession.addOutput(output)
            audioOutput = output
            captureSession.commitConfiguration()

            resetRingBuffer()
            startAudioEngineIfNeeded()
            captureSession.startRunning()
        } catch {
            captureSession.commitConfiguration()
        }
    }

    private func startAudioEngineIfNeeded() {
        guard !isEngineRunning else { return }

        guard let format = AVAudioFormat(
            commonFormat: .pcmFormatFloat32,
            sampleRate: targetSampleRate,
            channels: 2,
            interleaved: false
        ) else { return }

        let node = AVAudioSourceNode(format: format) { [weak self] _, _, frameCount, audioBufferList -> OSStatus in
            let abl = UnsafeMutableAudioBufferListPointer(audioBufferList)
            let count = Int(frameCount)
            guard let self, abl.count >= 2,
                  let leftPtr = abl[0].mData?.assumingMemoryBound(to: Float.self),
                  let rightPtr = abl[1].mData?.assumingMemoryBound(to: Float.self) else {
                for buf in abl {
                    if let data = buf.mData {
                        memset(data, 0, Int(buf.mDataByteSize))
                    }
                }
                return noErr
            }

            self.ringLock.withLockUnchecked { state in
                let gain: Float = state.muted ? 0.0 : state.gain
                let cap = state.capacityFrames
                let toRead = min(count, state.availableFrames)

                for i in 0..<toRead {
                    let idx = (state.readIndex + i) % cap
                    leftPtr[i]  = state.buffer[idx * 2] * gain
                    rightPtr[i] = state.buffer[idx * 2 + 1] * gain
                }
                state.readIndex = (state.readIndex + toRead) % cap
                state.availableFrames -= toRead

                // Silence any remainder on underrun
                if toRead < count {
                    for i in toRead..<count {
                        leftPtr[i] = 0
                        rightPtr[i] = 0
                    }
                }
            }
            return noErr
        }

        audioEngine.attach(node)
        audioEngine.connect(node, to: audioEngine.mainMixerNode, format: format)
        sourceNode = node

        do {
            try audioEngine.start()
            isEngineRunning = true
        } catch {
            isEngineRunning = false
        }
    }

    private func stopAudioEngine() {
        if isEngineRunning {
            audioEngine.stop()
            if let node = sourceNode {
                audioEngine.detach(node)
                sourceNode = nil
            }
            isEngineRunning = false
        }
        resetRingBuffer()
    }

    private func stopAll() {
        captureSession.stopRunning()
        stopAudioEngine()
    }

    private func resetRingBuffer() {
        ringLock.withLock { state in
            state.readIndex = 0
            state.writeIndex = 0
            state.availableFrames = 0
        }
    }

    // MARK: - AVCaptureAudioDataOutputSampleBufferDelegate

    func captureOutput(
        _ output: AVCaptureOutput,
        didOutput sampleBuffer: CMSampleBuffer,
        from connection: AVCaptureConnection
    ) {
        guard let blockBuffer = CMSampleBufferGetDataBuffer(sampleBuffer) else { return }
        var length = 0
        var dataPointer: UnsafeMutablePointer<Int8>?
        let status = CMBlockBufferGetDataPointer(
            blockBuffer,
            atOffset: 0,
            lengthAtOffsetOut: nil,
            totalLengthOut: &length,
            dataPointerOut: &dataPointer
        )
        guard status == kCMBlockBufferNoErr, let rawPtr = dataPointer, length >= 8 else { return }

        let frameCount = length / (MemoryLayout<Float>.stride * 2)
        let floats = UnsafeRawPointer(rawPtr).assumingMemoryBound(to: Float.self)

        ringLock.withLockUnchecked { state in
            let cap = state.capacityFrames

            // Adaptive low-latency drift trim: keep buffered latency near ~16ms
            if state.availableFrames + frameCount > maxBufferedFrames {
                let excess = (state.availableFrames + frameCount) - targetBufferedFrames
                let drop = min(excess, state.availableFrames)
                state.readIndex = (state.readIndex + drop) % cap
                state.availableFrames -= drop
            }

            let writable = min(frameCount, cap - state.availableFrames)
            for i in 0..<writable {
                let idx = (state.writeIndex + i) % cap
                state.buffer[idx * 2]     = floats[i * 2]
                state.buffer[idx * 2 + 1] = floats[i * 2 + 1]
            }
            state.writeIndex = (state.writeIndex + writable) % cap
            state.availableFrames += writable
        }
    }

    // MARK: - Permissions & Hot-Plug

    private func ensureMicrophonePermission() async -> Bool {
        switch AVCaptureDevice.authorizationStatus(for: .audio) {
        case .authorized:
            return true
        case .notDetermined:
            return await AVCaptureDevice.requestAccess(for: .audio)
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
