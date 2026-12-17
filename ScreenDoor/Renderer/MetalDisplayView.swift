import AppKit
import SwiftUI
import Metal
import QuartzCore

/// Direct `CAMetalLayer`-backed NSView for minimum presentation latency.
/// - In Native 60fps & 30->60 modes: zero display-link overhead (capture-driven presentation!).
/// - In 60->120 mode: activates `CAMetalDisplayLink` locked to 120Hz ProMotion!
final class MetalHostNSView: NSView, CAMetalDisplayLinkDelegate {
    private let renderer: MetalRenderer
    private var displayLink: CAMetalDisplayLink?
    private var isDisplayLinkActive = false

    init(renderer: MetalRenderer) {
        self.renderer = renderer
        super.init(frame: .zero)
        wantsLayer = true
        layerContentsRedrawPolicy = .duringViewResize
        // Ensure backing CAMetalLayer is instantiated and attached immediately
        _ = self.layer
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func makeBackingLayer() -> CALayer {
        let metalLayer = CAMetalLayer()
        metalLayer.backgroundColor = NSColor.black.cgColor
        metalLayer.isOpaque = true
        let refreshHz = window?.screen?.maximumFramesPerSecond ?? NSScreen.main?.maximumFramesPerSecond ?? 60
        renderer.attach(metalLayer: metalLayer, displayRefreshHz: refreshHz)
        return metalLayer
    }

    var metalLayer: CAMetalLayer? {
        layer as? CAMetalLayer
    }

    override func viewDidMoveToWindow() {
        super.viewDidMoveToWindow()
        updateDrawableSize()
        updateScreenRefreshRate()
        NotificationCenter.default.addObserver(
            self,
            selector: #selector(handleScreenChange),
            name: NSWindow.didChangeScreenNotification,
            object: window
        )
    }

    override func viewDidChangeBackingProperties() {
        super.viewDidChangeBackingProperties()
        updateDrawableSize()
        updateScreenRefreshRate()
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        updateDrawableSize()
    }

    isolated deinit {
        stopDisplayLink()
        NotificationCenter.default.removeObserver(self)
    }

    @objc private func handleScreenChange() {
        updateDrawableSize()
        updateScreenRefreshRate()
    }

    private func updateDrawableSize() {
        guard let metalLayer else { return }
        let scale = window?.backingScaleFactor ?? NSScreen.main?.backingScaleFactor ?? 2.0
        metalLayer.contentsScale = scale
        let pixelSize = CGSize(
            width: max(1, (bounds.width * scale).rounded()),
            height: max(1, (bounds.height * scale).rounded())
        )
        if metalLayer.drawableSize != pixelSize {
            metalLayer.drawableSize = pixelSize
        }
    }

    private func updateScreenRefreshRate() {
        let maxFPS = window?.screen?.maximumFramesPerSecond ?? NSScreen.main?.maximumFramesPerSecond ?? 60
        renderer.updateDisplayRefreshHz(maxFPS)
        if let link = displayLink {
            let target = Float(min(120, max(60, maxFPS)))
            link.preferredFrameRateRange = CAFrameRateRange(minimum: target, maximum: target, preferred: target)
        }
    }

    /// Enables 120Hz `CAMetalDisplayLink` only when 60->120 frame interpolation is active.
    func setDisplayLinkEnabled(_ enabled: Bool) {
        guard enabled != isDisplayLinkActive else { return }
        if enabled {
            startDisplayLink()
        } else {
            stopDisplayLink()
        }
    }

    private func startDisplayLink() {
        guard let metalLayer, displayLink == nil else { return }
        let link = CAMetalDisplayLink(metalLayer: metalLayer)
        link.delegate = self
        let maxFPS = window?.screen?.maximumFramesPerSecond ?? NSScreen.main?.maximumFramesPerSecond ?? 120
        let target = Float(min(120, max(60, maxFPS)))
        link.preferredFrameRateRange = CAFrameRateRange(minimum: target, maximum: target, preferred: target)
        link.preferredFrameLatency = 1 // Lowest possible display-link latency!
        link.add(to: .main, forMode: .common)
        displayLink = link
        isDisplayLinkActive = true
    }

    private func stopDisplayLink() {
        displayLink?.invalidate()
        displayLink = nil
        isDisplayLinkActive = false
    }

    // MARK: - CAMetalDisplayLinkDelegate (120Hz)

    nonisolated func metalDisplayLink(_ link: CAMetalDisplayLink, needsUpdate update: CAMetalDisplayLink.Update) {
        renderer.presentFromDisplayLink(drawable: update.drawable)
    }
}

/// SwiftUI wrapper around `MetalHostNSView`
struct MetalDisplayView: NSViewRepresentable {
    let renderer: MetalRenderer
    let interpolationMode: FrameInterpolationMode
    let displaySyncEnabled: Bool

    func makeNSView(context: Context) -> MetalHostNSView {
        let view = MetalHostNSView(renderer: renderer)
        view.metalLayer?.displaySyncEnabled = displaySyncEnabled
        view.setDisplayLinkEnabled(interpolationMode == .fps60to120)
        return view
    }

    func updateNSView(_ nsView: MetalHostNSView, context: Context) {
        nsView.metalLayer?.displaySyncEnabled = displaySyncEnabled
        nsView.setDisplayLinkEnabled(interpolationMode == .fps60to120)
    }
}
