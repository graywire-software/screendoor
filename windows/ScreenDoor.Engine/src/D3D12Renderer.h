#pragma once

#include "Common.h"
#include "RifeInterpolator.h"

namespace sd {

class D3D12Renderer {
public:
    D3D12Renderer();
    ~D3D12Renderer();

    D3D12Renderer(const D3D12Renderer&) = delete;
    D3D12Renderer& operator=(const D3D12Renderer&) = delete;

    bool Initialize(const std::wstring& shaderDir, const std::wstring& rifeModelPath);
    void Shutdown();

    /// Returns AddRef'd IDXGISwapChain3* for ISwapChainPanelNative::SetSwapChain.
    IDXGISwapChain3* GetSwapChainAddRef() const;

    void ResizeViewport(uint32_t pixelWidth, uint32_t pixelHeight, float scaleX, float scaleY);
    void SetDisplayRefreshHz(int32_t refreshHz);
    void UpdateSettings(const SD_RenderSettings& settings);
    void ResetTemporalState();

    /// Ingest a raw video frame from Media Foundation UVC capture (NV12 / YUY2 / BGRA).
    void IngestRawFrame(const RawVideoFrame& frame);

    /// Ingest a GPU-generated 1080p test pattern frame.
    void IngestTestPatternFrame(float timeSec, bool isDuplicateSlot, double arrivalTimeSec);

    void SetCaptureStatus(const std::wstring& statusMessage, bool receivingSignal);
    void SetCaptureLinkAndModesInfo(
        SD_UsbLinkSpeed speed,
        bool isBottlenecked,
        const std::wstring& linkLabel,
        int32_t activeMediaTypeIndex,
        int32_t forcedMediaTypeIndex,
        int32_t modesVersion);
    SD_TelemetrySnapshot GetTelemetrySnapshot() const;

    bool IsRifeReady() const { return m_rife.IsReady(); }
    std::wstring GetGpuName() const;
    std::wstring GetSelectedGpuId() const;
    std::vector<SD_GpuAdapterInfo> GetGpuAdapters() const;
    bool SelectAdapter(const std::wstring& adapterId);

private:
    static constexpr uint32_t kBackBufferCount = 3;
    static constexpr uint32_t kCmdContextCount = 4;
    static constexpr uint32_t kRifeQueryRingCount = 4;
    static constexpr uint32_t kRifeQueryBase = kCmdContextCount * 2;
    static constexpr uint32_t kTotalTimestampSlots = (kCmdContextCount + kRifeQueryRingCount) * 2;
    static constexpr uint32_t kDescriptorsPerContext = 32;
    static constexpr uint32_t kColorRingCount = 4;
    static constexpr uint32_t kInterpRingCount = 3;
    static constexpr uint32_t kLumaGridCount = 144; // 16 x 9

    enum class CmdTimingKind : uint8_t {
        None = 0,
        Upload,
        Present
    };

    struct CmdContext {
        ComPtr<ID3D12CommandAllocator> allocator;
        uint64_t fenceValue = 0;
        uint32_t descBase = 0;
        uint32_t cbOffset = 0;
        uint32_t index = 0;

        // Async DX12 GPU timing metadata resolved once fenceValue completes
        CmdTimingKind timingKind = CmdTimingKind::None;
        bool timingPending = false;
        bool isInterpolated = false;
        bool includeUpload = false;
        double arrivalTimeSec = 0.0;
        double presentSubmitSec = 0.0;
        double fallbackGpuMs = 0.0;
    };

    struct RifeTimingSlot {
        uint64_t fenceValue = 0;
        bool pending = false;
    };

    struct FrameUploadBuffer {
        ComPtr<ID3D12Resource> buffer;
        uint8_t* mapped = nullptr;
        uint64_t capacity = 0;
    };

    struct HandoffSlot {
        int32_t interpIdx = -1;
        int32_t realIdx = -1;
        double arrivalTimeSec = 0.0;
        enum class Phase { Idle, ShowInterpolated, ShowReal } phase = Phase::Idle;
        uint32_t srcWidth = 0;
        uint32_t srcHeight = 0;
    };

    bool InitializeDeviceResources(const std::wstring& preferredAdapterId);
    void ReleaseDeviceResources();
    bool CreateDeviceAndQueue(const std::wstring& preferredAdapterId);
    bool CreateSwapChain();
    bool CreateDescriptorHeapsAndContexts();
    bool CreatePipelines(const std::wstring& shaderDir);
    void CreateBackBufferRtvs();
    void ReleaseBackBufferRtvs();
    void EnsureSourceResources(uint32_t width, uint32_t height);
    void EnsureUpscaleResources(uint32_t dstWidth, uint32_t dstHeight);
    void EnsureUploadBuffer(FrameUploadBuffer& buf, uint64_t minBytes);

    CmdContext& BeginCommandList();
    uint64_t ExecuteCommandList(CmdContext& ctx);
    void WaitForFenceValue(uint64_t value);
    void FlushGpu();
    void RefreshClockCalibration();
    double GpuTickToSeconds(uint64_t gpuTick) const;
    void HarvestCompletedTimings();

    D3D12_CPU_DESCRIPTOR_HANDLE GetCpuDesc(uint32_t index) const;
    D3D12_GPU_DESCRIPTOR_HANDLE GetGpuDesc(uint32_t index) const;

    void Transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
    void UavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res);

    // Core GPU passes
    void RecordUploadAndConvert(
        ID3D12GraphicsCommandList* cmd,
        uint32_t& descCursor,
        uint32_t& cbCursor,
        const RawVideoFrame& frame,
        const SD_RenderSettings& settings,
        ID3D12Resource* dstColorTex);

    void RecordTestPattern(
        ID3D12GraphicsCommandList* cmd,
        uint32_t& descCursor,
        uint32_t& cbCursor,
        float timeSec,
        ID3D12Resource* dstColorTex);

    bool RunRifeInterpolation(
        ID3D12Resource* prevTex,
        ID3D12Resource* currTex,
        ID3D12Resource* outInterpTex,
        const SD_RenderSettings& settings,
        double* outRifeMs);

    bool PresentTexture(
        ID3D12Resource* srcTex,
        const SD_RenderSettings& settings,
        bool isInterpolated,
        bool isDuplicate,
        bool includeUpload,
        double arrivalTimeSec);

    // Luma probing for 30->60 duplicate & scene cut detection
    void SampleRawLumaGrid(const RawVideoFrame& frame, std::array<float, kLumaGridCount>& outGrid) const;
    static float MeanAbsDiff(const std::array<float, kLumaGridCount>& a, const std::array<float, kLumaGridCount>& b);

    // Background pacing thread (handles 60->120 presentation & 30->60 16ms native-30Hz fallback)
    void PacingThreadProc();
    void RecordDisplayTick(bool isInterpolated, bool isDuplicate, uint32_t outW, uint32_t outH);
    void RecordCaptureTick(double nowSec, uint32_t w, uint32_t h, const std::wstring& fmtName);

    // D3D12 & DirectML core objects
    ComPtr<IDXGIFactory6> m_factory;
    ComPtr<IDXGIAdapter1> m_adapter;
    ComPtr<ID3D12Device> m_device;
    ComPtr<ID3D12CommandQueue> m_cmdQueue;
    ComPtr<IDMLDevice> m_dmlDevice;
    ComPtr<IDXGISwapChain3> m_swapChain;
    HANDLE m_swapChainWaitable = nullptr;

    ComPtr<ID3D12GraphicsCommandList> m_cmdList;
    std::array<CmdContext, kCmdContextCount> m_contexts;
    uint32_t m_contextIndex = 0;

    ComPtr<ID3D12Fence> m_fence;
    uint64_t m_nextFenceValue = 1;
    HANDLE m_fenceEvent = nullptr;

    // Hardware DX12 GPU timestamp queries (zero-stall async GPU & pipeline latency telemetry)
    ComPtr<ID3D12QueryHeap> m_timestampHeap;
    ComPtr<ID3D12Resource> m_timestampReadback;
    const uint64_t* m_timestampMapped = nullptr;
    uint64_t m_gpuTimestampFreq = 0;
    uint64_t m_calGpuTick = 0;
    uint64_t m_calCpuTick = 0;
    double m_lastCalSec = 0.0;
    bool m_hasClockCalibration = false;
    std::array<RifeTimingSlot, kRifeQueryRingCount> m_rifeTimings{};
    uint32_t m_rifeTimingIndex = 0;
    double m_lastUploadGpuMs = 0.0;
    double m_lastRifeGpuMs = 0.0;

    // Descriptor heaps
    ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    uint32_t m_rtvDescSize = 0;
    ComPtr<ID3D12DescriptorHeap> m_srvUavHeap;
    uint32_t m_srvUavDescSize = 0;

    // Upload constant buffer ring (mapped persistently)
    ComPtr<ID3D12Resource> m_cbUploadBuffer;
    uint8_t* m_cbMapped = nullptr;
    static constexpr uint32_t kCbBytesPerContext = 4096;

    // Backbuffers
    std::array<ComPtr<ID3D12Resource>, kBackBufferCount> m_backBuffers;
    uint32_t m_viewportWidth = 1280;
    uint32_t m_viewportHeight = 720;
    float m_scaleX = 1.0f;
    float m_scaleY = 1.0f;
    bool m_swapChainNeedsResize = false;

    // Root signatures & PSOs
    ComPtr<ID3D12RootSignature> m_computeRootSig;
    ComPtr<ID3D12RootSignature> m_presentRootSig;
    ComPtr<ID3D12PipelineState> m_convertNV12Pso;
    ComPtr<ID3D12PipelineState> m_convertYUY2Pso;
    ComPtr<ID3D12PipelineState> m_fsrEasuPso;
    ComPtr<ID3D12PipelineState> m_fsrRcasPso;
    ComPtr<ID3D12PipelineState> m_packTensorPso;
    ComPtr<ID3D12PipelineState> m_unpackTensorPso;
    ComPtr<ID3D12PipelineState> m_testPatternPso;
    ComPtr<ID3D12PipelineState> m_presentPso;

    // Source upload & conversion resources
    uint32_t m_sourceWidth = 0;
    uint32_t m_sourceHeight = 0;
    FrameUploadBuffer m_frameUpload;
    uint64_t m_lastUploadFence = 0;
    ComPtr<ID3D12Resource> m_yPlaneTex;
    ComPtr<ID3D12Resource> m_uvPlaneTex;
    ComPtr<ID3D12Resource> m_yuy2Tex;
    ComPtr<ID3D12Resource> m_bgraTex;

    // Color & interpolated frame rings (RGBA8_UNORM)
    std::array<ComPtr<ID3D12Resource>, kColorRingCount> m_colorRing;
    uint32_t m_colorRingIndex = 0;
    int32_t m_lastUniqueColorIndex = -1;

    std::array<ComPtr<ID3D12Resource>, kInterpRingCount> m_interpRing;
    uint32_t m_interpRingIndex = 0;

    // FSR 1.0 upscaling intermediate targets
    uint32_t m_upscaleWidth = 0;
    uint32_t m_upscaleHeight = 0;
    ComPtr<ID3D12Resource> m_fsrEasuTex;
    ComPtr<ID3D12Resource> m_fsrRcasTex;

    // ONNX Runtime + DirectML RIFE interpolator
    RifeInterpolator m_rife;

    // Temporal / 30->60 state
    std::array<float, kLumaGridCount> m_lastUniqueLuma{};
    std::array<float, kLumaGridCount> m_lastFrameLuma{};
    bool m_hasUniqueHistory = false;
    int32_t m_lastInterpMode = SD_INTERP_OFF;
    int32_t m_uniqueRunLength = 0;
    int32_t m_pendingReal30to60Idx = -1;
    double m_pendingReal30to60DeadlineSec = 0.0;
    double m_pendingReal30to60ArrivalSec = 0.0;

    // 60->120 handoff & pacing thread
    mutable std::mutex m_handoffMutex;
    HandoffSlot m_handoff;
    std::atomic<bool> m_pacingRunning{false};
    std::thread m_pacingThread;

    // Settings & synchronization
    mutable std::mutex m_settingsMutex;
    SD_RenderSettings m_settings{
        SD_UPSCALE_OFF,
        SD_INTERP_OFF,
        SD_RIFE_QUALITY_FAST,
        SD_RANGE_LIMITED,
        SD_MATRIX_BT709,
        0.0f,
        1
    };

    std::mutex m_gpuMutex;
    std::atomic<bool> m_pacingWantsGpu{false};

    // Telemetry
    mutable std::mutex m_metricsMutex;
    std::vector<double> m_captureTimestamps;
    std::vector<double> m_displayTimestamps;
    std::vector<double> m_recentFrameTimesMs;
    double m_lastDisplayTickSec = 0.0;
    double m_gpuTotalMs = 0.0;
    double m_interpMs = 0.0;
    double m_upscaleMs = 0.0;
    double m_captureToPresentMs = 0.0;
    int32_t m_droppedFrames = 0;
    int32_t m_displayRefreshHz = 60;
    uint32_t m_metricInputW = 0;
    uint32_t m_metricInputH = 0;
    uint32_t m_metricOutputW = 0;
    uint32_t m_metricOutputH = 0;
    bool m_duplicateDetected = false;
    bool m_interpolatedActive = false;
    bool m_isReceivingSignal = false;
    std::wstring m_pixelFormatName = L"—";
    std::wstring m_gpuId;
    std::wstring m_gpuName;
    std::wstring m_shaderDir;
    std::wstring m_rifeModelPath;
    std::wstring m_statusMessage = L"Searching for USB capture card…";
    SD_UsbLinkSpeed m_usbLinkSpeed = SD_USB_SPEED_UNKNOWN;
    bool m_usbIsBottlenecked = false;
    std::wstring m_usbLinkLabel;
    int32_t m_activeMediaTypeIndex = -1;
    int32_t m_forcedMediaTypeIndex = -1;
    int32_t m_captureModesVersion = 0;
};

} // namespace sd
