import SwiftUI
import AppKit

/// Compact Liquid Glass floating volume slider view that binds directly to `AppState.audioVolume`
/// so it mirrors the slider in `SettingsWindowView` in real time.
struct LiquidGlassVolumeView: View {
    @Bindable var state: AppState
    let onDismiss: () -> Void

    private var speakerSymbol: String {
        if state.isAudioMuted || state.audioVolume < 0.005 {
            return "speaker.slash.fill"
        } else if state.audioVolume < 0.35 {
            return "speaker.wave.1.fill"
        } else if state.audioVolume < 0.75 {
            return "speaker.wave.2.fill"
        } else {
            return "speaker.wave.3.fill"
        }
    }

    var body: some View {
        HStack(spacing: 12) {
            Button {
                state.isAudioMuted.toggle()
            } label: {
                Image(systemName: speakerSymbol)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(state.isAudioMuted ? .secondary : .primary)
                    .frame(width: 24, height: 24)
                    .contentTransition(.symbolEffect(.replace))
            }
            .buttonStyle(.plain)
            .help(state.isAudioMuted ? "Unmute Audio (M)" : "Mute Audio (M)")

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
            .frame(width: 190)

            Text("\(Int((state.audioVolume * 100).rounded()))%")
                .font(.system(size: 13, weight: .semibold, design: .monospaced))
                .foregroundStyle(state.isAudioMuted ? .secondary : .primary)
                .frame(width: 42, alignment: .trailing)

            Button {
                onDismiss()
            } label: {
                Image(systemName: "xmark")
                    .font(.system(size: 10, weight: .bold))
                    .foregroundStyle(.secondary)
                    .frame(width: 20, height: 20)
            }
            .buttonStyle(.plain)
            .help("Close")
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .glassEffect(.regular.interactive(), in: Capsule())
        .padding(12) // Shadow breathing room inside transparent NSPanel
    }
}

/// Manages the floating, borderless Liquid Glass volume panel.
/// Works seamlessly over both windowed and fullscreen gameplay and dismisses when clicking outside or pressing Esc.
@MainActor
final class VolumeHUDController {
    private var panel: NSPanel?
    private var localMouseMonitor: Any?
    private var localKeyMonitor: Any?

    func toggle(state: AppState) {
        if let panel, panel.isVisible {
            dismiss()
        } else {
            show(state: state)
        }
    }

    func show(state: AppState) {
        let contentView = LiquidGlassVolumeView(state: state) { [weak self] in
            self?.dismiss()
        }
        let hosting = NSHostingController(rootView: contentView)
        let fittingSize = hosting.sizeThatFits(in: CGSize(width: 400, height: 100))

        let targetPanel: NSPanel
        if let existing = panel {
            existing.contentViewController = hosting
            existing.setContentSize(fittingSize)
            targetPanel = existing
        } else {
            let p = NSPanel(
                contentRect: NSRect(origin: .zero, size: fittingSize),
                styleMask: [.borderless, .nonactivatingPanel],
                backing: .buffered,
                defer: false
            )
            p.isOpaque = false
            p.backgroundColor = .clear
            p.hasShadow = false // Liquid Glass renders its own specular shadow
            p.level = .floating
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient]
            p.isMovableByWindowBackground = true
            p.contentViewController = hosting
            self.panel = p
            targetPanel = p
        }

        positionPanel(targetPanel)
        targetPanel.alphaValue = 0
        targetPanel.orderFrontRegardless()
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.16
            targetPanel.animator().alphaValue = 1
        }
        installDismissMonitors()
    }

    func dismiss() {
        removeDismissMonitors()
        guard let panel, panel.isVisible else { return }
        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.12
            panel.animator().alphaValue = 0
        } completionHandler: { [weak panel] in
            panel?.orderOut(nil)
        }
    }

    private func positionPanel(_ panel: NSPanel) {
        let size = panel.frame.size
        // Anchor cleanly near the top-center of the active ScreenDoor window (or screen)
        if let anchorWindow = NSApp.windows.first(where: { $0.isVisible && $0 != panel && $0.title != "ScreenDoor Settings" }) {
            let wf = anchorWindow.frame
            let x = wf.midX - size.width * 0.5
            let y = wf.maxY - size.height - 28
            panel.setFrameOrigin(NSPoint(x: x.rounded(), y: y.rounded()))
        } else if let screen = NSScreen.main {
            let vf = screen.visibleFrame
            let x = vf.midX - size.width * 0.5
            let y = vf.maxY - size.height - 18
            panel.setFrameOrigin(NSPoint(x: x.rounded(), y: y.rounded()))
        }
    }

    private func installDismissMonitors() {
        removeDismissMonitors()

        localMouseMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown, .rightMouseDown]) { [weak self] event in
            guard let self, let panel = self.panel, panel.isVisible else { return event }
            if event.window != panel {
                self.dismiss()
            }
            return event
        }

        localKeyMonitor = NSEvent.addLocalMonitorForEvents(matching: .keyDown) { [weak self] event in
            guard let self, let panel = self.panel, panel.isVisible else { return event }
            if event.keyCode == 53 || event.keyCode == 36 { // Escape or Return
                self.dismiss()
                return nil
            }
            return event
        }
    }

    private func removeDismissMonitors() {
        if let m = localMouseMonitor {
            NSEvent.removeMonitor(m)
            localMouseMonitor = nil
        }
        if let k = localKeyMonitor {
            NSEvent.removeMonitor(k)
            localKeyMonitor = nil
        }
    }
}
