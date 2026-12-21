import SwiftUI
import AppKit

/// Top-level coordinator owning the capture, audio, renderer, test pattern, and telemetry timer.
@MainActor
final class ScreenDoorController {
    let appState = AppState()
    let renderer: MetalRenderer
    let videoCapture: VideoCaptureEngine
    let audioEngine: AudioPassthroughEngine
    let testPattern: TestPatternGenerator
    let volumeHUD = VolumeHUDController()

    private var telemetryTask: Task<Void, Never>?
    private var screenAwakeActivity: NSObjectProtocol?

    init() {
        do {
            self.renderer = try MetalRenderer(appState: appState)
        } catch {
            fatalError("ScreenDoor requires an Apple Silicon / Metal-capable Mac: \(error)")
        }
        self.videoCapture = VideoCaptureEngine(renderer: renderer, appState: appState)
        self.audioEngine = AudioPassthroughEngine(appState: appState)
        self.testPattern = TestPatternGenerator(renderer: renderer)

        wireCallbacks()
        updateKeepScreenAwake(appState.keepScreenAwake)
        startTelemetryPolling()
        videoCapture.start()
        audioEngine.start()

        if CommandLine.arguments.contains("--self-test") {
            runAutomatedSelfTest()
        } else if CommandLine.arguments.contains("--dump-menus") {
            runMenuDump()
        }
    }

    isolated deinit {
        if let token = screenAwakeActivity {
            ProcessInfo.processInfo.endActivity(token)
        }
    }

    func refreshAllDevices() {
        videoCapture.refreshDevicesAndStart(autoSelectExternal: true)
        audioEngine.refreshDevicesAndStart(autoSelectExternal: true)
    }

    func refreshVideoDevices() {
        videoCapture.refreshDevicesAndStart(autoSelectExternal: true)
    }

    func refreshAudioDevices() {
        audioEngine.refreshDevicesAndStart(autoSelectExternal: true)
    }

    func toggleVolumeSlider() {
        volumeHUD.toggle(state: appState)
    }

    private func updateKeepScreenAwake(_ enabled: Bool) {
        if enabled {
            if screenAwakeActivity == nil {
                screenAwakeActivity = ProcessInfo.processInfo.beginActivity(
                    options: [.idleDisplaySleepDisabled, .userInitiated],
                    reason: "Keep screen awake during ScreenDoor playback"
                )
            }
        } else if let token = screenAwakeActivity {
            ProcessInfo.processInfo.endActivity(token)
            screenAwakeActivity = nil
        }
    }

    private func runMenuDump() {
        Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(600))
            Self.pruneSystemMenus()
            if let mainMenu = NSApp.mainMenu {
                for item in mainMenu.items {
                    print("MENU: \(item.title)")
                    if let sub = item.submenu {
                        for subItem in sub.items {
                            if subItem.isSeparatorItem {
                                print("  ---")
                            } else {
                                let key = subItem.keyEquivalent.isEmpty ? "" : " [\(subItem.keyEquivalent)]"
                                print("  - \(subItem.title)\(key)")
                            }
                        }
                    }
                }
            }
            fflush(stdout)
            NSApp.terminate(nil)
        }
    }

    static func pruneSystemMenus() {
        guard let mainMenu = NSApp.mainMenu else { return }

        // Remove File, Edit, and empty Format menus entirely
        for title in ["File", "Edit", "Format"] {
            if let item = mainMenu.items.first(where: { $0.title == title }) {
                mainMenu.removeItem(item)
            }
        }

        // Remove automatic window-tabbing items from View menu if present
        if let viewMenu = mainMenu.items.first(where: { $0.title == "View" })?.submenu {
            for item in viewMenu.items {
                if item.action == #selector(NSWindow.toggleTabBar(_:))
                    || item.action == #selector(NSWindow.toggleTabOverview(_:))
                    || item.title == "Show Tab Bar"
                    || item.title == "Hide Tab Bar"
                    || item.title == "Show All Tabs" {
                    viewMenu.removeItem(item)
                }
            }
        }

        // Collapse any consecutive separators inside View and Video menus
        for menuTitle in ["View", "Video"] {
            if let menu = mainMenu.items.first(where: { $0.title == menuTitle })?.submenu {
                var prevWasSep = true
                for item in menu.items {
                    if item.isSeparatorItem {
                        if prevWasSep {
                            menu.removeItem(item)
                        } else {
                            prevWasSep = true
                        }
                    } else {
                        prevWasSep = false
                    }
                }
                while let last = menu.items.last, last.isSeparatorItem {
                    menu.removeItem(last)
                }
            }
        }
    }

    private func runAutomatedSelfTest() {
        Task { @MainActor [weak self] in
            guard let self else { return }
            NSApp.setActivationPolicy(.regular)
            NSApp.activate(ignoringOtherApps: true)
            let stages: [(String, UpscalingMode, FrameInterpolationMode)] = [
                ("Native 1080p60",        .off,      .off),
                ("MetalFX 1440p",         .qhd1440p, .off),
                ("MetalFX 4K",            .uhd4k,    .off),
                ("MetalFX 30->60",        .off,      .fps30to60),
                ("MetalFX 60->120",       .off,      .fps60to120),
                ("MetalFX 4K + 60->120",  .uhd4k,    .fps60to120)
            ]
            // Initial warmup for UVC device startup + window presentation
            try? await Task.sleep(for: .seconds(1.8))
            for (name, scale, interp) in stages {
                self.appState.upscalingMode = scale
                self.appState.interpolationMode = interp
                try? await Task.sleep(for: .seconds(1.6))
                let t = self.renderer.snapshotTelemetry()
                let line = String(
                    format: "[SELF-TEST] %-22s | cap=%.1f fps | disp=%.1f fps | present=%.2f ms | interp=%.2f ms | pipe=%.2f ms | %dx%d %@ -> %dx%d | dropped=%d",
                    (name as NSString).utf8String!,
                    t.captureFPS, t.displayFPS, t.gpuTotalMs, t.interpMs, t.captureToPresentMs,
                    t.inputWidth, t.inputHeight, t.pixelFormatName, t.outputWidth, t.outputHeight, t.droppedFrames
                )
                print(line)
                fflush(stdout)
            }
            NSApp.terminate(nil)
        }
    }

    private func wireCallbacks() {
        appState.onVideoConfigChanged = { [weak self] in
            self?.videoCapture.reconfigureFromState()
        }
        appState.onAudioConfigChanged = { [weak self] in
            self?.audioEngine.reconfigureFromState()
        }
        appState.onAudioGainChanged = { [weak self] in
            guard let self else { return }
            self.audioEngine.updateGain(
                volume: self.appState.audioVolume,
                muted: self.appState.isAudioMuted
            )
        }
        appState.onDisplaySyncChanged = { [weak self] enabled in
            self?.renderer.updateDisplaySync(enabled)
        }
        appState.onKeepScreenAwakeChanged = { [weak self] enabled in
            self?.updateKeepScreenAwake(enabled)
        }
        appState.onTestPatternToggled = { [weak self] active in
            guard let self else { return }
            self.renderer.resetState()
            if active {
                self.videoCapture.setPausedForTestPattern(true)
                self.testPattern.start(cadence: self.appState.testPatternCadence)
            } else {
                self.testPattern.stop()
                self.videoCapture.setPausedForTestPattern(false)
            }
        }
        appState.onTestPatternCadenceChanged = { [weak self] cadence in
            self?.testPattern.setCadence(cadence)
        }
    }

    private func startTelemetryPolling() {
        telemetryTask = Task { @MainActor [weak self] in
            while !Task.isCancelled {
                try? await Task.sleep(for: .milliseconds(250))
                guard let self else { break }
                self.appState.telemetry = self.renderer.snapshotTelemetry()
            }
        }
    }
}

final class ScreenDoorAppDelegate: NSObject, NSApplicationDelegate {
    func applicationWillFinishLaunching(_ notification: Notification) {
        NSWindow.allowsAutomaticWindowTabbing = false
        UserDefaults.standard.set(true, forKey: "NSDisabledDictationMenuItem")
        UserDefaults.standard.set(true, forKey: "NSDisabledCharacterPaletteMenuItem")
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        DispatchQueue.main.async {
            ScreenDoorController.pruneSystemMenus()
        }
        // Re-prune once more after SwiftUI finishes populating dynamic menu bar items
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.25) {
            ScreenDoorController.pruneSystemMenus()
        }
    }
}

@main
struct ScreenDoorApp: App {
    @NSApplicationDelegateAdaptor(ScreenDoorAppDelegate.self) private var appDelegate
    @Environment(\.openWindow) private var openWindow
    @State private var controller = ScreenDoorController()

    var body: some Scene {
        WindowGroup("ScreenDoor") {
            ContentView(
                state: controller.appState,
                renderer: controller.renderer,
                onRefreshDevices: { controller.refreshAllDevices() }
            )
        }
        .windowStyle(.hiddenTitleBar)
        .defaultSize(width: 1280, height: 720)
        .commands {
            // Remove File and Edit default groups (menus themselves are removed by pruneSystemMenus)
            CommandGroup(replacing: .newItem) {}
            CommandGroup(replacing: .undoRedo) {}
            CommandGroup(replacing: .pasteboard) {}
            CommandGroup(replacing: .textEditing) {}

            // MARK: - View Menu (Performance Overlay, Keep Screen Awake, Settings, + native macOS Enter Full Screen)
            CommandGroup(replacing: .sidebar) {}
            CommandGroup(replacing: .toolbar) {
                Toggle("Performance Overlay", isOn: Binding(
                    get: { controller.appState.showTelemetryHUD },
                    set: { controller.appState.showTelemetryHUD = $0 }
                ))
                .keyboardShortcut("i", modifiers: [])

                Toggle("Keep Screen Awake", isOn: Binding(
                    get: { controller.appState.keepScreenAwake },
                    set: { controller.appState.keepScreenAwake = $0 }
                ))

                Button("Settings…") {
                    openWindow(id: "settings")
                }
                .keyboardShortcut(",", modifiers: .command)
            }

            // MARK: - Video Menu (Capture, MetalFX Upscaling & Frame Gen, Signal Options)
            CommandMenu("Video") {
                Menu("Capture Device") {
                    if controller.appState.availableVideoDevices.isEmpty {
                        Text("No Capture Devices Found")
                    } else {
                        ForEach(controller.appState.availableVideoDevices) { dev in
                            Button {
                                controller.appState.isTestPatternActive = false
                                controller.appState.selectedVideoDeviceID = dev.id
                            } label: {
                                let active = !controller.appState.isTestPatternActive && controller.appState.selectedVideoDeviceID == dev.id
                                Text(active ? "✓ \(dev.name)" : dev.name)
                            }
                        }
                    }
                    Divider()
                    Toggle("Test Pattern (1080p)", isOn: Binding(
                        get: { controller.appState.isTestPatternActive },
                        set: { controller.appState.isTestPatternActive = $0 }
                    ))
                    .keyboardShortcut("t", modifiers: [])

                    if controller.appState.isTestPatternActive {
                        Menu("Test Pattern Cadence") {
                            ForEach(TestPatternCadence.allCases) { cadence in
                                Button {
                                    controller.appState.testPatternCadence = cadence
                                } label: {
                                    let active = controller.appState.testPatternCadence == cadence
                                    Text(active ? "✓ \(cadence.rawValue)" : cadence.rawValue)
                                }
                            }
                        }
                    }

                    Divider()
                    Button("Refresh Video Devices") {
                        controller.refreshVideoDevices()
                    }
                    .keyboardShortcut("r", modifiers: .command)
                }

                Section("MetalFX Spatial Upscaling") {
                    Button {
                        controller.appState.upscalingMode = .off
                    } label: {
                        Text(controller.appState.upscalingMode == .off ? "✓ Off (Native 1080p)" : "Off (Native 1080p)")
                    }
                    .keyboardShortcut("1", modifiers: [])

                    Button {
                        controller.appState.upscalingMode = .qhd1440p
                    } label: {
                        Text(controller.appState.upscalingMode == .qhd1440p ? "✓ MetalFX 1440p" : "MetalFX 1440p")
                    }
                    .keyboardShortcut("2", modifiers: [])
                    .disabled(!controller.appState.isMetalFXSpatialSupported)

                    Button {
                        controller.appState.upscalingMode = .uhd4k
                    } label: {
                        Text(controller.appState.upscalingMode == .uhd4k ? "✓ MetalFX 4K" : "MetalFX 4K")
                    }
                    .keyboardShortcut("3", modifiers: [])
                    .disabled(!controller.appState.isMetalFXSpatialSupported)
                }

                Section("MetalFX Frame Interpolation") {
                    Button {
                        controller.appState.interpolationMode = .off
                    } label: {
                        Text(controller.appState.interpolationMode == .off ? "✓ Off (Lowest Latency)" : "Off (Lowest Latency)")
                    }
                    .keyboardShortcut("q", modifiers: [])

                    Button {
                        controller.appState.interpolationMode = .fps30to60
                    } label: {
                        Text(controller.appState.interpolationMode == .fps30to60 ? "✓ 30 → 60 fps" : "30 → 60 fps")
                    }
                    .keyboardShortcut("w", modifiers: [])
                    .disabled(!controller.appState.isMetalFXInterpSupported)

                    Button {
                        controller.appState.interpolationMode = .fps60to120
                    } label: {
                        Text(controller.appState.interpolationMode == .fps60to120 ? "✓ 60 → 120 fps" : "60 → 120 fps")
                    }
                    .keyboardShortcut("e", modifiers: [])
                    .disabled(!controller.appState.isMetalFXInterpSupported)
                }

                Menu("USB Pixel Format") {
                    ForEach(CapturePixelFormatPreference.allCases) { pref in
                        Button {
                            controller.appState.preferredPixelFormat = pref
                        } label: {
                            let active = controller.appState.preferredPixelFormat == pref
                            Text(active ? "✓ \(pref.description)" : pref.description)
                        }
                    }
                }

                Menu("HDMI Color Range") {
                    ForEach(ColorRangeMode.allCases) { range in
                        Button {
                            controller.appState.colorRangeMode = range
                        } label: {
                            let active = controller.appState.colorRangeMode == range
                            Text(active ? "✓ \(range.rawValue)" : range.rawValue)
                        }
                    }
                }

                Menu("Color Matrix") {
                    ForEach(ColorMatrixMode.allCases) { matrix in
                        Button {
                            controller.appState.colorMatrixMode = matrix
                        } label: {
                            let active = controller.appState.colorMatrixMode == matrix
                            Text(active ? "✓ \(matrix.rawValue)" : matrix.rawValue)
                        }
                    }
                }

                Toggle("Display VSync", isOn: Binding(
                    get: { controller.appState.displaySyncEnabled },
                    set: { controller.appState.displaySyncEnabled = $0 }
                ))
            }

            // MARK: - Audio Menu
            CommandMenu("Audio") {
                Menu("Audio Input") {
                    Button {
                        controller.appState.selectedAudioDeviceID = nil
                    } label: {
                        Text(controller.appState.selectedAudioDeviceID == nil ? "✓ None (Disabled)" : "None (Disabled)")
                    }

                    if !controller.appState.availableAudioDevices.isEmpty {
                        Divider()
                        ForEach(controller.appState.availableAudioDevices) { dev in
                            Button {
                                controller.appState.selectedAudioDeviceID = dev.id
                            } label: {
                                let active = controller.appState.selectedAudioDeviceID == dev.id
                                Text(active ? "✓ \(dev.name)" : dev.name)
                            }
                        }
                    }

                    Divider()
                    Button("Refresh Audio Devices") {
                        controller.refreshAudioDevices()
                    }
                }

                Divider()

                Toggle("Mute Audio", isOn: Binding(
                    get: { controller.appState.isAudioMuted },
                    set: { controller.appState.isAudioMuted = $0 }
                ))
                .keyboardShortcut("m", modifiers: [])

                Divider()

                Button("Adjust volume (\(Int((controller.appState.audioVolume * 100).rounded()))%)") {
                    controller.toggleVolumeSlider()
                }
            }
        }

        // Standalone Settings Window opened via Edit -> Settings…
        Window("ScreenDoor Settings", id: "settings") {
            SettingsWindowView(
                state: controller.appState,
                onRefreshDevices: { controller.refreshAllDevices() }
            )
        }
        .windowResizability(.contentSize)
    }
}
