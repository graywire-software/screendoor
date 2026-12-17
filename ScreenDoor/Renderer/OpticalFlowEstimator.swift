import Foundation
import Metal

/// Ultra-fast 4-level coarse-to-fine pyramidal GPU optical flow estimator.
/// Outputs motion vectors in `inputWidth x inputHeight` (quarter-res, e.g. 480x270) pixel units
/// following MetalFX's exact convention: `mv = prevPos - currPos` (with `motionVectorScaleX/Y = 1.0`).
final class OpticalFlowEstimator {
    private let device: MTLDevice
    private let buildQuarterLumaPSO: MTLComputePipelineState
    private let downsampleLuma2xPSO: MTLComputePipelineState
    private let coarseInitPSO: MTLComputePipelineState
    private let refineLKPSO: MTLComputePipelineState
    private let bilateralSmoothPSO: MTLComputePipelineState

    // Pyramid sizes: level 0 (480x270), level 1 (240x135), level 2 (120x68), level 3 (60x34)
    private(set) var flowWidth: Int = 0
    private(set) var flowHeight: Int = 0

    // Two full luma pyramids (slot A & slot B) ping-ponged between previous and current frames
    private var lumaPyramids: [[MTLTexture]] = [[], []]
    private var currentPyramidSlot: Int = 0
    private var hasPreviousPyramid: Bool = false

    // Flow textures at each pyramid level + scratch texture for final bilateral smooth
    private var flowLevels: [MTLTexture] = []
    private var smoothedFlowTexture: MTLTexture?

    private struct FlowRefineUniforms {
        var hasCoarseInput: UInt32
        var iterations: UInt32
        var maxMagnitude: Float
        var regularization: Float
    }

    init(device: MTLDevice, library: MTLLibrary) throws {
        self.device = device
        self.buildQuarterLumaPSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "buildQuarterLuma")!
        )
        self.downsampleLuma2xPSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "downsampleLuma2x")!
        )
        self.coarseInitPSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "opticalFlowCoarseInit")!
        )
        self.refineLKPSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "opticalFlowRefineLK")!
        )
        self.bilateralSmoothPSO = try device.makeComputePipelineState(
            function: library.makeFunction(name: "opticalFlowBilateralSmooth")!
        )
    }

    var motionTexture: MTLTexture? { smoothedFlowTexture }

    func resetHistory() {
        hasPreviousPyramid = false
    }

    func ensureSize(sourceWidth: Int, sourceHeight: Int, extraMotionUsage: MTLTextureUsage) {
        let targetW = max(64, sourceWidth / 4)
        let targetH = max(36, sourceHeight / 4)
        if targetW == flowWidth && targetH == flowHeight && smoothedFlowTexture != nil {
            return
        }

        flowWidth = targetW
        flowHeight = targetH
        hasPreviousPyramid = false

        var dims: [(Int, Int)] = []
        var w = targetW
        var h = targetH
        for _ in 0..<4 {
            dims.append((max(8, w), max(8, h)))
            w = (w + 1) / 2
            h = (h + 1) / 2
        }

        func makeLuma(_ width: Int, _ height: Int) -> MTLTexture {
            let td = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .r16Float,
                width: width,
                height: height,
                mipmapped: false
            )
            td.usage = [.shaderRead, .shaderWrite]
            td.storageMode = .private
            return device.makeTexture(descriptor: td)!
        }

        func makeFlow(_ width: Int, _ height: Int, usage: MTLTextureUsage) -> MTLTexture {
            let td = MTLTextureDescriptor.texture2DDescriptor(
                pixelFormat: .rg16Float,
                width: width,
                height: height,
                mipmapped: false
            )
            td.usage = usage
            td.storageMode = .private
            return device.makeTexture(descriptor: td)!
        }

        lumaPyramids = [
            dims.map { makeLuma($0.0, $0.1) },
            dims.map { makeLuma($0.0, $0.1) }
        ]
        flowLevels = dims.map { makeFlow($0.0, $0.1, usage: [.shaderRead, .shaderWrite]) }
        smoothedFlowTexture = makeFlow(
            targetW,
            targetH,
            usage: extraMotionUsage.union([.shaderRead, .shaderWrite])
        )
    }

    /// Builds the current frame's luma pyramid and, if a previous frame exists, computes
    /// dense motion vectors from `curr -> prev` directly into `motionTexture`.
    /// Returns `true` if motion vectors were computed (false on the very first frame).
    @discardableResult
    func encode(
        commandBuffer: MTLCommandBuffer,
        currentColorTexture: MTLTexture,
        resetHistory: Bool
    ) -> Bool {
        guard flowLevels.count == 4, let finalMotion = smoothedFlowTexture else {
            return false
        }

        let prevSlot = currentPyramidSlot
        currentPyramidSlot = 1 - currentPyramidSlot
        let currPyr = lumaPyramids[currentPyramidSlot]
        let prevPyr = lumaPyramids[prevSlot]

        guard let encoder = commandBuffer.makeComputeCommandEncoder() else { return false }
        encoder.label = "ScreenDoor.OpticalFlow"

        // 1. Build 4-level luma pyramid for the current frame
        encoder.setComputePipelineState(buildQuarterLumaPSO)
        encoder.setTexture(currentColorTexture, index: 0)
        encoder.setTexture(currPyr[0], index: 1)
        dispatch2D(encoder: encoder, pipeline: buildQuarterLumaPSO, width: currPyr[0].width, height: currPyr[0].height)

        encoder.setComputePipelineState(downsampleLuma2xPSO)
        for level in 1..<4 {
            encoder.setTexture(currPyr[level - 1], index: 0)
            encoder.setTexture(currPyr[level], index: 1)
            dispatch2D(encoder: encoder, pipeline: downsampleLuma2xPSO, width: currPyr[level].width, height: currPyr[level].height)
        }

        if resetHistory || !hasPreviousPyramid {
            encoder.endEncoding()
            hasPreviousPyramid = true
            return false
        }

        // 2. Coarse block-match initialization at coarsest level (level 3, e.g. 60x34)
        encoder.setComputePipelineState(coarseInitPSO)
        encoder.setTexture(currPyr[3], index: 0)
        encoder.setTexture(prevPyr[3], index: 1)
        encoder.setTexture(flowLevels[3], index: 2)
        dispatch2D(encoder: encoder, pipeline: coarseInitPSO, width: flowLevels[3].width, height: flowLevels[3].height)

        // 3. Coarse-to-fine Lucas-Kanade refinement: Level 2 -> Level 1 -> Level 0
        encoder.setComputePipelineState(refineLKPSO)
        let maxMags: [Float] = [48.0, 24.0, 12.0]
        let iters: [UInt32]  = [3, 3, 2]
        let regs: [Float]    = [0.0025, 0.002, 0.0015]

        for level in (0...2).reversed() {
            var uniforms = FlowRefineUniforms(
                hasCoarseInput: 1,
                iterations: iters[level],
                maxMagnitude: maxMags[level],
                regularization: regs[level]
            )
            encoder.setTexture(currPyr[level], index: 0)
            encoder.setTexture(prevPyr[level], index: 1)
            encoder.setTexture(flowLevels[level + 1], index: 2)
            encoder.setTexture(flowLevels[level], index: 3)
            encoder.setBytes(&uniforms, length: MemoryLayout<FlowRefineUniforms>.stride, index: 0)
            dispatch2D(
                encoder: encoder,
                pipeline: refineLKPSO,
                width: flowLevels[level].width,
                height: flowLevels[level].height
            )
        }

        // 4. Edge-aware bilateral smoothing into final motionTexture for MetalFX
        encoder.setComputePipelineState(bilateralSmoothPSO)
        encoder.setTexture(flowLevels[0], index: 0)
        encoder.setTexture(currPyr[0], index: 1)
        encoder.setTexture(finalMotion, index: 2)
        dispatch2D(encoder: encoder, pipeline: bilateralSmoothPSO, width: finalMotion.width, height: finalMotion.height)

        encoder.endEncoding()
        return true
    }

    private func dispatch2D(
        encoder: MTLComputeCommandEncoder,
        pipeline: MTLComputePipelineState,
        width: Int,
        height: Int
    ) {
        let tw = min(16, pipeline.threadExecutionWidth)
        let th = max(1, min(16, pipeline.maxTotalThreadsPerThreadgroup / tw))
        let threadsPerGroup = MTLSize(width: tw, height: th, depth: 1)
        let threadsPerGrid = MTLSize(width: width, height: height, depth: 1)
        encoder.dispatchThreads(threadsPerGrid, threadsPerThreadgroup: threadsPerGroup)
    }
}
