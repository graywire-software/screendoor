#include "D3D12Renderer.h"
#include <cwctype>
#include <mmsystem.h>

namespace sd {

namespace {

constexpr D3D12_RESOURCE_STATES kShaderResourceAll =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

struct ColorConversionCB {
    uint32_t width;
    uint32_t height;
    uint32_t fullRange;
    uint32_t colorMatrix;
    uint32_t packedOrder;
    uint32_t pad[3];
};

struct FsrCB {
    uint32_t srcWidth;
    uint32_t srcHeight;
    uint32_t dstWidth;
    uint32_t dstHeight;
    float sharpness;
    float pad[3];
};

struct TensorPackCB {
    uint32_t srcWidth;
    uint32_t srcHeight;
    uint32_t tensorWidth;
    uint32_t tensorHeight;
    uint32_t isFp16;
    uint32_t validWidth;
    uint32_t validHeight;
    uint32_t pad;
};

struct TestPatternCB {
    uint32_t width;
    uint32_t height;
    float timeSec;
    float pad;
};

struct PresentCB {
    float scaleX;
    float scaleY;
    float sharpness;
    float pad;
    float texelW;
    float texelH;
    float pad2[2];
};

ComPtr<ID3DBlob> CompileShader(const std::wstring& path, const char* entry, const char* target) {
    ComPtr<ID3DBlob> bytecode;
    ComPtr<ID3DBlob> errors;
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS;
    HRESULT hr = D3DCompileFromFile(
        path.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry, target, flags, 0, &bytecode, &errors);
    if (FAILED(hr)) {
        std::string errMsg = errors
            ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize())
            : HrToString(hr);
        throw std::runtime_error(std::string("HLSL compile failed (") + entry + "): " + errMsg);
    }
    return bytecode;
}

ComPtr<ID3D12Resource> CreateTexture2D(
    ID3D12Device* device,
    uint32_t width,
    uint32_t height,
    DXGI_FORMAT format,
    D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES initialState)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;

    ComPtr<ID3D12Resource> tex;
    ThrowIfFailed(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, initialState, nullptr, IID_PPV_ARGS(&tex)),
        "CreateTexture2D");
    return tex;
}

std::wstring LuidToString(const LUID& luid) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%08X:%08X", static_cast<uint32_t>(luid.HighPart), static_cast<uint32_t>(luid.LowPart));
    return buf;
}

std::wstring TrimAdapterName(const WCHAR* rawName) {
    std::wstring s = rawName ? rawName : L"";
    while (!s.empty() && iswspace(s.back())) {
        s.pop_back();
    }
    return s;
}

} // namespace

D3D12Renderer::D3D12Renderer() = default;

D3D12Renderer::~D3D12Renderer() {
    Shutdown();
}

std::wstring D3D12Renderer::GetGpuName() const {
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    return m_gpuName;
}

std::wstring D3D12Renderer::GetSelectedGpuId() const {
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    return m_gpuId;
}

std::vector<SD_GpuAdapterInfo> D3D12Renderer::GetGpuAdapters() const {
    std::vector<SD_GpuAdapterInfo> result;
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) || !factory) {
        return result;
    }

    std::vector<std::wstring> seenIds;
    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapterByGpuPreference(
                idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(candidate->GetDesc1(&desc))) continue;
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (FAILED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) {
            continue;
        }

        std::wstring id = LuidToString(desc.AdapterLuid);
        if (std::find(seenIds.begin(), seenIds.end(), id) != seenIds.end()) continue;
        seenIds.push_back(id);

        SD_GpuAdapterInfo info{};
        CopyWideString(info.id, 64, id);
        CopyWideString(info.name, 128, TrimAdapterName(desc.Description));
        info.dedicatedVramMB = static_cast<uint64_t>(desc.DedicatedVideoMemory / (1024ull * 1024ull));
        info.isHardware = 1;
        result.push_back(info);
    }

    return result;
}

bool D3D12Renderer::Initialize(const std::wstring& shaderDir, const std::wstring& rifeModelPath) {
    m_shaderDir = shaderDir;
    m_rifeModelPath = rifeModelPath;
    if (!InitializeDeviceResources(L"")) {
        return false;
    }
    m_pacingRunning.store(true);
    m_pacingThread = std::thread(&D3D12Renderer::PacingThreadProc, this);
    return true;
}

bool D3D12Renderer::InitializeDeviceResources(const std::wstring& preferredAdapterId) {
    try {
        if (!CreateDeviceAndQueue(preferredAdapterId)) return false;
        if (!CreateSwapChain()) return false;
        if (!CreateDescriptorHeapsAndContexts()) return false;
        if (!CreatePipelines(m_shaderDir)) return false;
        CreateBackBufferRtvs();

        // Initialize ONNX Runtime + DirectML RIFE interpolator on our shared DX12 device & queue
        m_rife.Initialize(m_device.Get(), m_dmlDevice.Get(), m_cmdQueue.Get(), m_rifeModelPath);
        return true;
    } catch (const std::exception& ex) {
        std::string msg = ex.what();
        std::lock_guard<std::mutex> lk(m_metricsMutex);
        m_statusMessage = L"DX12 init failed: " + std::wstring(msg.begin(), msg.end());
        return false;
    }
}

void D3D12Renderer::ReleaseDeviceResources() {
    FlushGpu();

    m_rife.Shutdown();
    FlushGpu();
    ReleaseBackBufferRtvs();

    if (m_cbUploadBuffer && m_cbMapped) {
        m_cbUploadBuffer->Unmap(0, nullptr);
        m_cbMapped = nullptr;
    }
    if (m_timestampReadback && m_timestampMapped) {
        D3D12_RANGE emptyWritten{0, 0};
        m_timestampReadback->Unmap(0, &emptyWritten);
        m_timestampMapped = nullptr;
    }
    if (m_frameUpload.buffer && m_frameUpload.mapped) {
        m_frameUpload.buffer->Unmap(0, nullptr);
        m_frameUpload.mapped = nullptr;
    }
    m_frameUpload.capacity = 0;

    if (m_swapChainWaitable) {
        CloseHandle(m_swapChainWaitable);
        m_swapChainWaitable = nullptr;
    }
    if (m_fenceEvent) {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }

    m_presentPso.Reset();
    m_testPatternPso.Reset();
    m_unpackTensorPso.Reset();
    m_packTensorPso.Reset();
    m_fsrRcasPso.Reset();
    m_fsrEasuPso.Reset();
    m_convertYUY2Pso.Reset();
    m_convertNV12Pso.Reset();
    m_presentRootSig.Reset();
    m_computeRootSig.Reset();

    m_fsrEasuTex.Reset();
    m_fsrRcasTex.Reset();
    for (auto& t : m_colorRing) t.Reset();
    for (auto& t : m_interpRing) t.Reset();
    m_yPlaneTex.Reset();
    m_uvPlaneTex.Reset();
    m_yuy2Tex.Reset();
    m_bgraTex.Reset();
    m_frameUpload.buffer.Reset();
    m_cbUploadBuffer.Reset();
    m_timestampReadback.Reset();
    m_timestampHeap.Reset();
    m_cmdList.Reset();
    for (auto& c : m_contexts) c = CmdContext{};
    m_fence.Reset();
    m_rtvHeap.Reset();
    m_srvUavHeap.Reset();
    m_swapChain.Reset();
    m_dmlDevice.Reset();
    m_cmdQueue.Reset();
    m_device.Reset();
    m_adapter.Reset();
    m_factory.Reset();

    m_sourceWidth = 0;
    m_sourceHeight = 0;
    m_upscaleWidth = 0;
    m_upscaleHeight = 0;
    m_lastUploadFence = 0;
    m_nextFenceValue = 1;
    m_contextIndex = 0;
    m_gpuTimestampFreq = 0;
    m_calGpuTick = 0;
    m_calCpuTick = 0;
    m_lastCalSec = 0.0;
    m_hasClockCalibration = false;
    m_rifeTimings = {};
    m_rifeTimingIndex = 0;
    m_lastUploadGpuMs = 0.0;
    m_lastRifeGpuMs = 0.0;
    m_colorRingIndex = 0;
    m_lastUniqueColorIndex = -1;
    m_interpRingIndex = 0;
    m_hasUniqueHistory = false;
    m_lastInterpMode = SD_INTERP_OFF;
    m_uniqueRunLength = 0;
    m_pendingReal30to60Idx = -1;
    m_pendingReal30to60DeadlineSec = 0.0;
    m_pendingReal30to60ArrivalSec = 0.0;

    {
        std::lock_guard<std::mutex> hlk(m_handoffMutex);
        m_handoff = HandoffSlot{};
    }
    {
        std::lock_guard<std::mutex> mlk(m_metricsMutex);
        m_gpuTotalMs = 0.0;
        m_interpMs = 0.0;
        m_upscaleMs = 0.0;
        m_captureToPresentMs = 0.0;
        m_lastDisplayTickSec = 0.0;
        m_recentFrameTimesMs.clear();
    }
}

void D3D12Renderer::Shutdown() {
    m_pacingRunning.store(false);
    if (m_pacingThread.joinable()) {
        m_pacingThread.join();
    }

    std::lock_guard<std::mutex> lk(m_gpuMutex);
    ReleaseDeviceResources();
}

bool D3D12Renderer::SelectAdapter(const std::wstring& adapterId) {
    if (adapterId.empty() || adapterId == GetSelectedGpuId()) {
        return true;
    }

    m_pacingRunning.store(false);
    if (m_pacingThread.joinable()) {
        m_pacingThread.join();
    }

    std::lock_guard<std::mutex> lk(m_gpuMutex);
    std::wstring prevId;
    std::wstring prevStatus;
    {
        std::lock_guard<std::mutex> mlk(m_metricsMutex);
        prevId = m_gpuId;
        prevStatus = m_statusMessage;
    }

    ReleaseDeviceResources();

    bool ok = InitializeDeviceResources(adapterId);
    if (!ok) {
        ReleaseDeviceResources();
        if (!prevId.empty() && prevId != adapterId) {
            ok = InitializeDeviceResources(prevId);
        }
    }

    if (ok) {
        {
            std::lock_guard<std::mutex> mlk(m_metricsMutex);
            m_statusMessage = prevStatus;
        }
        m_pacingRunning.store(true);
        m_pacingThread = std::thread(&D3D12Renderer::PacingThreadProc, this);
    }

    return ok && (GetSelectedGpuId() == adapterId);
}

bool D3D12Renderer::CreateDeviceAndQueue(const std::wstring& preferredAdapterId) {
    ThrowIfFailed(CreateDXGIFactory2(0, IID_PPV_ARGS(&m_factory)), "CreateDXGIFactory2");

    auto tryCreateOnAdapter = [&](IDXGIAdapter1* candidate, D3D_FEATURE_LEVEL fl) -> bool {
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(candidate->GetDesc1(&desc))) return false;
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) return false;
        if (SUCCEEDED(D3D12CreateDevice(candidate, fl, IID_PPV_ARGS(&m_device)))) {
            m_adapter = candidate;
            std::lock_guard<std::mutex> mlk(m_metricsMutex);
            m_gpuName = TrimAdapterName(desc.Description);
            m_gpuId = LuidToString(desc.AdapterLuid);
            return true;
        }
        return false;
    };

    // 1. Honor user-selected adapter LUID if provided
    if (!preferredAdapterId.empty()) {
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> candidate;
            if (m_factory->EnumAdapterByGpuPreference(
                    idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(candidate->GetDesc1(&desc))) continue;
            if (LuidToString(desc.AdapterLuid) != preferredAdapterId) continue;

            if (tryCreateOnAdapter(candidate.Get(), D3D_FEATURE_LEVEL_12_0) ||
                tryCreateOnAdapter(candidate.Get(), D3D_FEATURE_LEVEL_11_0)) {
                break;
            }
        }
    }

    // 2. Pick best hardware-agnostic high-performance DX12 GPU (NVIDIA, AMD, or Intel)
    if (!m_device) {
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> candidate;
            if (m_factory->EnumAdapterByGpuPreference(
                    idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (tryCreateOnAdapter(candidate.Get(), D3D_FEATURE_LEVEL_12_0)) {
                break;
            }
        }
    }

    // 3. Fallback to Feature Level 11_0 if needed
    if (!m_device) {
        for (UINT idx = 0;; ++idx) {
            ComPtr<IDXGIAdapter1> candidate;
            if (m_factory->EnumAdapters1(idx, &candidate) == DXGI_ERROR_NOT_FOUND) break;
            if (tryCreateOnAdapter(candidate.Get(), D3D_FEATURE_LEVEL_11_0)) {
                break;
            }
        }
    }

    if (!m_device) {
        throw std::runtime_error("No DirectX 12 hardware adapter found.");
    }

    D3D12_COMMAND_QUEUE_DESC qDesc{};
    qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    if (FAILED(m_device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&m_cmdQueue)))) {
        qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        ThrowIfFailed(m_device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(&m_cmdQueue)), "CreateCommandQueue");
    }

    // Create DirectML device on the exact same ID3D12Device (hardware-agnostic across AMD/Intel/NVIDIA)
    HRESULT dmlHr = DMLCreateDevice1(
        m_device.Get(),
        DML_CREATE_DEVICE_FLAG_NONE,
        DML_FEATURE_LEVEL_5_0,
        IID_PPV_ARGS(&m_dmlDevice));
    if (FAILED(dmlHr)) {
        dmlHr = DMLCreateDevice(m_device.Get(), DML_CREATE_DEVICE_FLAG_NONE, IID_PPV_ARGS(&m_dmlDevice));
    }
    ThrowIfFailed(dmlHr, "DMLCreateDevice");

    ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!m_fenceEvent) throw std::runtime_error("CreateEvent failed");

    return true;
}

bool D3D12Renderer::CreateSwapChain() {
    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = m_viewportWidth;
    scDesc.Height = m_viewportHeight;
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.Stereo = FALSE;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = kBackBufferCount;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scDesc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    ComPtr<IDXGISwapChain1> sc1;
    ThrowIfFailed(m_factory->CreateSwapChainForComposition(
        m_cmdQueue.Get(), &scDesc, nullptr, &sc1), "CreateSwapChainForComposition");
    ThrowIfFailed(sc1.As(&m_swapChain), "QueryInterface IDXGISwapChain3");

    if (m_scaleX != 1.0f || m_scaleY != 1.0f) {
        DXGI_MATRIX_3X2_F invScale{};
        invScale._11 = 1.0f / m_scaleX;
        invScale._22 = 1.0f / m_scaleY;
        m_swapChain->SetMatrixTransform(&invScale);
    }

    m_swapChain->SetMaximumFrameLatency(1);
    m_swapChainWaitable = m_swapChain->GetFrameLatencyWaitableObject();
    return true;
}

bool D3D12Renderer::CreateDescriptorHeapsAndContexts() {
    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = kBackBufferCount;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&m_rtvHeap)), "CreateRTVHeap");
    m_rtvDescSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC srvDesc{};
    srvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srvDesc.NumDescriptors = kCmdContextCount * kDescriptorsPerContext;
    srvDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&srvDesc, IID_PPV_ARGS(&m_srvUavHeap)), "CreateSRVUAVHeap");
    m_srvUavDescSize = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    for (uint32_t i = 0; i < kCmdContextCount; ++i) {
        ThrowIfFailed(m_device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_contexts[i].allocator)),
            "CreateCommandAllocator");
        m_contexts[i].descBase = i * kDescriptorsPerContext;
        m_contexts[i].cbOffset = i * kCbBytesPerContext;
        m_contexts[i].index = i;
    }

    ThrowIfFailed(m_device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_contexts[0].allocator.Get(), nullptr, IID_PPV_ARGS(&m_cmdList)),
        "CreateCommandList");
    ThrowIfFailed(m_cmdList->Close(), "Close initial cmdList");

    // Persistently mapped upload constant buffer ring
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC cbDesc{};
    cbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    cbDesc.Width = kCmdContextCount * kCbBytesPerContext;
    cbDesc.Height = 1;
    cbDesc.DepthOrArraySize = 1;
    cbDesc.MipLevels = 1;
    cbDesc.SampleDesc.Count = 1;
    cbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ThrowIfFailed(m_device->CreateCommittedResource(
        &uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&m_cbUploadBuffer)), "CreateCBBuffer");
    D3D12_RANGE readRange{0, 0};
    ThrowIfFailed(m_cbUploadBuffer->Map(0, &readRange, reinterpret_cast<void**>(&m_cbMapped)), "MapCBBuffer");

    // Hardware GPU timestamp query heap & persistently mapped readback buffer (non-fatal if unsupported)
    if (SUCCEEDED(m_cmdQueue->GetTimestampFrequency(&m_gpuTimestampFreq)) && m_gpuTimestampFreq > 0) {
        D3D12_QUERY_HEAP_DESC qhDesc{};
        qhDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhDesc.Count = kTotalTimestampSlots;
        if (SUCCEEDED(m_device->CreateQueryHeap(&qhDesc, IID_PPV_ARGS(&m_timestampHeap)))) {
            D3D12_HEAP_PROPERTIES rbHeap{};
            rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rbDesc{};
            rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rbDesc.Width = static_cast<UINT64>(kTotalTimestampSlots) * sizeof(uint64_t);
            rbDesc.Height = 1;
            rbDesc.DepthOrArraySize = 1;
            rbDesc.MipLevels = 1;
            rbDesc.SampleDesc.Count = 1;
            rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(m_device->CreateCommittedResource(
                    &rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, IID_PPV_ARGS(&m_timestampReadback)))) {
                void* mapped = nullptr;
                if (SUCCEEDED(m_timestampReadback->Map(0, nullptr, &mapped))) {
                    m_timestampMapped = reinterpret_cast<const uint64_t*>(mapped);
                    RefreshClockCalibration();
                } else {
                    m_timestampReadback.Reset();
                    m_timestampHeap.Reset();
                }
            } else {
                m_timestampHeap.Reset();
            }
        }
    }

    return true;
}

bool D3D12Renderer::CreatePipelines(const std::wstring& shaderDir) {
    // Shared compute root signature:
    //  [0] CBV b0
    //  [1] SRV table (t0..t1)
    //  [2] UAV table (u0)
    //  Static linear clamp sampler (s0)
    D3D12_DESCRIPTOR_RANGE srvRange{};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = 2;
    srvRange.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uavRange{};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = 1;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srvRange;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uavRange;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC linearSampler{};
    linearSampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linearSampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linearSampler.ShaderRegister = 0;
    linearSampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC csRsDesc{};
    csRsDesc.NumParameters = 3;
    csRsDesc.pParameters = params;
    csRsDesc.NumStaticSamplers = 1;
    csRsDesc.pStaticSamplers = &linearSampler;

    ComPtr<ID3DBlob> sigBlob, errBlob;
    ThrowIfFailed(D3D12SerializeRootSignature(&csRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob),
        "SerializeComputeRootSig");
    ThrowIfFailed(m_device->CreateRootSignature(
        0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_computeRootSig)),
        "CreateComputeRootSig");

    // Present root signature: [0] CBV b0, [1] SRV table t0, static linear sampler s0
    D3D12_DESCRIPTOR_RANGE presentSrvRange{};
    presentSrvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    presentSrvRange.NumDescriptors = 1;
    presentSrvRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER presentParams[2]{};
    presentParams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    presentParams[0].Descriptor.ShaderRegister = 0;
    presentParams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    presentParams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    presentParams[1].DescriptorTable.NumDescriptorRanges = 1;
    presentParams[1].DescriptorTable.pDescriptorRanges = &presentSrvRange;
    presentParams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC gfxRsDesc{};
    gfxRsDesc.NumParameters = 2;
    gfxRsDesc.pParameters = presentParams;
    gfxRsDesc.NumStaticSamplers = 1;
    gfxRsDesc.pStaticSamplers = &linearSampler;

    sigBlob.Reset();
    errBlob.Reset();
    ThrowIfFailed(D3D12SerializeRootSignature(&gfxRsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob),
        "SerializePresentRootSig");
    ThrowIfFailed(m_device->CreateRootSignature(
        0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&m_presentRootSig)),
        "CreatePresentRootSig");

    auto makeComputePso = [&](const std::wstring& file, const char* entry) {
        auto cs = CompileShader(shaderDir + L"\\" + file, entry, "cs_5_1");
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = m_computeRootSig.Get();
        psoDesc.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
        ComPtr<ID3D12PipelineState> pso;
        ThrowIfFailed(m_device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)), entry);
        return pso;
    };

    m_convertNV12Pso = makeComputePso(L"VideoConversion.hlsl", "ConvertNV12ToRGBA");
    m_convertYUY2Pso = makeComputePso(L"VideoConversion.hlsl", "ConvertYUY2ToRGBA");
    m_fsrEasuPso     = makeComputePso(L"Fsr1.hlsl",            "FsrEasuCS");
    m_fsrRcasPso     = makeComputePso(L"Fsr1.hlsl",            "FsrRcasCS");
    m_packTensorPso  = makeComputePso(L"TensorPack.hlsl",      "PackRGBAToTensorCS");
    m_unpackTensorPso= makeComputePso(L"TensorPack.hlsl",      "UnpackTensorToRGBACS");
    m_testPatternPso = makeComputePso(L"TestPattern.hlsl",     "GenerateTestPatternCS");

    auto vs = CompileShader(shaderDir + L"\\Present.hlsl", "PresentVS", "vs_5_1");
    auto ps = CompileShader(shaderDir + L"\\Present.hlsl", "PresentPS", "ps_5_1");

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gfxDesc{};
    gfxDesc.pRootSignature = m_presentRootSig.Get();
    gfxDesc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
    gfxDesc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
    gfxDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gfxDesc.SampleMask = UINT_MAX;
    gfxDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gfxDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gfxDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gfxDesc.NumRenderTargets = 1;
    gfxDesc.RTVFormats[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    gfxDesc.SampleDesc.Count = 1;
    ThrowIfFailed(m_device->CreateGraphicsPipelineState(&gfxDesc, IID_PPV_ARGS(&m_presentPso)), "CreatePresentPSO");

    return true;
}

void D3D12Renderer::CreateBackBufferRtvs() {
    D3D12_CPU_DESCRIPTOR_HANDLE h = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < kBackBufferCount; ++i) {
        ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])), "SwapChain::GetBuffer");
        m_device->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, h);
        h.ptr += m_rtvDescSize;
    }
}

void D3D12Renderer::ReleaseBackBufferRtvs() {
    for (auto& bb : m_backBuffers) bb.Reset();
}

IDXGISwapChain3* D3D12Renderer::GetSwapChainAddRef() const {
    if (!m_swapChain) return nullptr;
    m_swapChain->AddRef();
    return m_swapChain.Get();
}

void D3D12Renderer::ResizeViewport(uint32_t pixelWidth, uint32_t pixelHeight, float scaleX, float scaleY) {
    pixelWidth = std::max(64u, pixelWidth);
    pixelHeight = std::max(64u, pixelHeight);
    scaleX = (scaleX > 0.1f) ? scaleX : 1.0f;
    scaleY = (scaleY > 0.1f) ? scaleY : 1.0f;

    std::lock_guard<std::mutex> lk(m_gpuMutex);
    if (pixelWidth == m_viewportWidth && pixelHeight == m_viewportHeight &&
        std::fabs(scaleX - m_scaleX) < 0.001f && std::fabs(scaleY - m_scaleY) < 0.001f) {
        return;
    }

    m_viewportWidth = pixelWidth;
    m_viewportHeight = pixelHeight;
    m_scaleX = scaleX;
    m_scaleY = scaleY;

    if (!m_swapChain) return;

    FlushGpu();
    ReleaseBackBufferRtvs();
    HRESULT hr = m_swapChain->ResizeBuffers(
        kBackBufferCount,
        m_viewportWidth,
        m_viewportHeight,
        DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (SUCCEEDED(hr)) {
        DXGI_MATRIX_3X2_F invScale{};
        invScale._11 = 1.0f / m_scaleX;
        invScale._22 = 1.0f / m_scaleY;
        m_swapChain->SetMatrixTransform(&invScale);
        CreateBackBufferRtvs();
    }
}

void D3D12Renderer::SetDisplayRefreshHz(int32_t refreshHz) {
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    m_displayRefreshHz = std::max(30, refreshHz);
}

void D3D12Renderer::UpdateSettings(const SD_RenderSettings& settings) {
    std::lock_guard<std::mutex> lk(m_settingsMutex);
    m_settings = settings;
}

void D3D12Renderer::ResetTemporalState() {
    std::lock_guard<std::mutex> lk(m_gpuMutex);
    m_hasUniqueHistory = false;
    m_lastUniqueColorIndex = -1;
    m_uniqueRunLength = 0;
    m_pendingReal30to60Idx = -1;
    m_pendingReal30to60DeadlineSec = 0.0;
    m_pendingReal30to60ArrivalSec = 0.0;
    std::lock_guard<std::mutex> hlk(m_handoffMutex);
    m_handoff.phase = HandoffSlot::Phase::Idle;
    m_handoff.interpIdx = -1;
    m_handoff.realIdx = -1;
    m_handoff.arrivalTimeSec = 0.0;
}

void D3D12Renderer::SetCaptureStatus(const std::wstring& statusMessage, bool receivingSignal) {
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    m_statusMessage = statusMessage;
    m_isReceivingSignal = receivingSignal;
}

void D3D12Renderer::SetCaptureLinkAndModesInfo(
    SD_UsbLinkSpeed speed,
    bool isBottlenecked,
    const std::wstring& linkLabel,
    int32_t activeMediaTypeIndex,
    int32_t forcedMediaTypeIndex,
    int32_t modesVersion)
{
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    m_usbLinkSpeed = speed;
    m_usbIsBottlenecked = isBottlenecked;
    m_usbLinkLabel = linkLabel;
    m_activeMediaTypeIndex = activeMediaTypeIndex;
    m_forcedMediaTypeIndex = forcedMediaTypeIndex;
    m_captureModesVersion = modesVersion;
}

void D3D12Renderer::EnsureSourceResources(uint32_t width, uint32_t height) {
    if (m_sourceWidth == width && m_sourceHeight == height && m_colorRing[0]) return;

    FlushGpu();
    m_sourceWidth = width;
    m_sourceHeight = height;

    m_yPlaneTex = CreateTexture2D(m_device.Get(), width, height, DXGI_FORMAT_R8_UNORM,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_uvPlaneTex = CreateTexture2D(m_device.Get(), std::max(1u, width / 2), std::max(1u, height / 2),
        DXGI_FORMAT_R8G8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_yuy2Tex = CreateTexture2D(m_device.Get(), std::max(1u, width / 2), height,
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_bgraTex = CreateTexture2D(m_device.Get(), width, height,
        DXGI_FORMAT_B8G8R8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, kShaderResourceAll);

    for (uint32_t i = 0; i < kColorRingCount; ++i) {
        m_colorRing[i] = CreateTexture2D(m_device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kShaderResourceAll);
    }
    for (uint32_t i = 0; i < kInterpRingCount; ++i) {
        m_interpRing[i] = CreateTexture2D(m_device.Get(), width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kShaderResourceAll);
    }

    EnsureUploadBuffer(m_frameUpload, static_cast<uint64_t>(AlignUp(width * 4u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)) * height);

    m_colorRingIndex = 0;
    m_lastUniqueColorIndex = -1;
    m_interpRingIndex = 0;
    m_hasUniqueHistory = false;
    m_uniqueRunLength = 0;
    m_pendingReal30to60Idx = -1;
    {
        std::lock_guard<std::mutex> hlk(m_handoffMutex);
        m_handoff.phase = HandoffSlot::Phase::Idle;
        m_handoff.interpIdx = -1;
        m_handoff.realIdx = -1;
        m_handoff.srcWidth = width;
        m_handoff.srcHeight = height;
    }
}

void D3D12Renderer::EnsureUpscaleResources(uint32_t dstWidth, uint32_t dstHeight) {
    if (m_upscaleWidth == dstWidth && m_upscaleHeight == dstHeight && m_fsrEasuTex && m_fsrRcasTex) return;

    FlushGpu();
    m_upscaleWidth = dstWidth;
    m_upscaleHeight = dstHeight;

    m_fsrEasuTex = CreateTexture2D(m_device.Get(), dstWidth, dstHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kShaderResourceAll);
    m_fsrRcasTex = CreateTexture2D(m_device.Get(), dstWidth, dstHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kShaderResourceAll);
}

void D3D12Renderer::EnsureUploadBuffer(FrameUploadBuffer& buf, uint64_t minBytes) {
    if (buf.buffer && buf.capacity >= minBytes) return;

    FlushGpu();
    if (buf.buffer && buf.mapped) {
        buf.buffer->Unmap(0, nullptr);
        buf.mapped = nullptr;
    }
    buf.buffer.Reset();

    uint64_t allocSize = AlignUp64(minBytes, 65536ull);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = allocSize;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ThrowIfFailed(m_device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, IID_PPV_ARGS(&buf.buffer)), "CreateFrameUploadBuffer");
    D3D12_RANGE range{0, 0};
    ThrowIfFailed(buf.buffer->Map(0, &range, reinterpret_cast<void**>(&buf.mapped)), "MapFrameUploadBuffer");
    buf.capacity = allocSize;
}

D3D12Renderer::CmdContext& D3D12Renderer::BeginCommandList() {
    auto& ctx = m_contexts[m_contextIndex];
    m_contextIndex = (m_contextIndex + 1) % kCmdContextCount;
    WaitForFenceValue(ctx.fenceValue);
    HarvestCompletedTimings();
    RefreshClockCalibration();
    ctx.timingPending = false;
    ctx.timingKind = CmdTimingKind::None;
    ctx.arrivalTimeSec = 0.0;
    ctx.presentSubmitSec = 0.0;
    ctx.fallbackGpuMs = 0.0;
    ThrowIfFailed(ctx.allocator->Reset(), "Allocator::Reset");
    ThrowIfFailed(m_cmdList->Reset(ctx.allocator.Get(), nullptr), "CmdList::Reset");
    ID3D12DescriptorHeap* heaps[] = { m_srvUavHeap.Get() };
    m_cmdList->SetDescriptorHeaps(1, heaps);
    if (m_timestampHeap && m_timestampReadback) {
        m_cmdList->EndQuery(m_timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, ctx.index * 2);
    }
    return ctx;
}

uint64_t D3D12Renderer::ExecuteCommandList(CmdContext& ctx) {
    if (m_timestampHeap && m_timestampReadback) {
        const uint32_t qBase = ctx.index * 2;
        m_cmdList->EndQuery(m_timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qBase + 1);
        m_cmdList->ResolveQueryData(
            m_timestampHeap.Get(),
            D3D12_QUERY_TYPE_TIMESTAMP,
            qBase,
            2,
            m_timestampReadback.Get(),
            static_cast<UINT64>(qBase) * sizeof(uint64_t));
    }
    ThrowIfFailed(m_cmdList->Close(), "CmdList::Close");
    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_cmdQueue->ExecuteCommandLists(1, lists);
    uint64_t fv = m_nextFenceValue++;
    ThrowIfFailed(m_cmdQueue->Signal(m_fence.Get(), fv), "Queue::Signal");
    ctx.fenceValue = fv;
    return fv;
}

void D3D12Renderer::WaitForFenceValue(uint64_t value) {
    if (value == 0 || m_fence->GetCompletedValue() >= value) return;
    ThrowIfFailed(m_fence->SetEventOnCompletion(value, m_fenceEvent), "Fence::SetEventOnCompletion");
    WaitForSingleObject(m_fenceEvent, 5000);
}

void D3D12Renderer::FlushGpu() {
    if (!m_cmdQueue || !m_fence) return;
    uint64_t fv = m_nextFenceValue++;
    if (SUCCEEDED(m_cmdQueue->Signal(m_fence.Get(), fv))) {
        WaitForFenceValue(fv);
    }
}

void D3D12Renderer::RefreshClockCalibration() {
    if (!m_cmdQueue || m_gpuTimestampFreq == 0) return;
    double now = NowSeconds();
    if (m_hasClockCalibration && (now - m_lastCalSec) < 1.0) return;
    UINT64 gpuTs = 0, cpuTs = 0;
    if (SUCCEEDED(m_cmdQueue->GetClockCalibration(&gpuTs, &cpuTs))) {
        m_calGpuTick = gpuTs;
        m_calCpuTick = cpuTs;
        m_lastCalSec = now;
        m_hasClockCalibration = true;
    }
}

double D3D12Renderer::GpuTickToSeconds(uint64_t gpuTick) const {
    double calCpuSec = static_cast<double>(m_calCpuTick) / QpcFrequency();
    double deltaGpuSec = static_cast<double>(static_cast<int64_t>(gpuTick - m_calGpuTick))
        / static_cast<double>(m_gpuTimestampFreq);
    return calCpuSec + deltaGpuSec;
}

void D3D12Renderer::HarvestCompletedTimings() {
    if (!m_fence) return;
    const uint64_t completed = m_fence->GetCompletedValue();
    const bool hasGpuTs = (m_timestampMapped != nullptr && m_gpuTimestampFreq > 0);
    const double invFreqMs = hasGpuTs ? (1000.0 / static_cast<double>(m_gpuTimestampFreq)) : 0.0;

    // Pass 1: Harvest completed RIFE (Pack + DirectML RIFE + Unpack) GPU timestamps
    for (uint32_t s = 0; s < kRifeQueryRingCount; ++s) {
        auto& slot = m_rifeTimings[s];
        if (!slot.pending || completed < slot.fenceValue) continue;
        slot.pending = false;
        if (hasGpuTs) {
            uint64_t t0 = m_timestampMapped[kRifeQueryBase + s * 2 + 0];
            uint64_t t1 = m_timestampMapped[kRifeQueryBase + s * 2 + 1];
            if (t1 > t0) {
                double rifeMs = static_cast<double>(t1 - t0) * invFreqMs;
                if (rifeMs > 0.0 && rifeMs < 250.0) {
                    m_lastRifeGpuMs = rifeMs;
                    std::lock_guard<std::mutex> mlk(m_metricsMutex);
                    m_interpMs = (m_interpMs == 0.0) ? rifeMs : (m_interpMs * 0.85 + rifeMs * 0.15);
                }
            }
        }
    }

    // Pass 2: Harvest completed Upload/Convert GPU timestamps before Present contexts
    for (auto& ctx : m_contexts) {
        if (!ctx.timingPending || ctx.timingKind != CmdTimingKind::Upload || completed < ctx.fenceValue) continue;
        ctx.timingPending = false;
        if (hasGpuTs) {
            uint64_t t0 = m_timestampMapped[ctx.index * 2 + 0];
            uint64_t t1 = m_timestampMapped[ctx.index * 2 + 1];
            if (t1 > t0) {
                double upMs = static_cast<double>(t1 - t0) * invFreqMs;
                if (upMs > 0.0 && upMs < 250.0) {
                    m_lastUploadGpuMs = upMs;
                }
            }
        }
    }

    // Pass 3: Harvest completed Present (FSR + Present) GPU timestamps & true end-to-end pipeline latency
    for (auto& ctx : m_contexts) {
        if (!ctx.timingPending || ctx.timingKind != CmdTimingKind::Present || completed < ctx.fenceValue) continue;
        ctx.timingPending = false;

        double presentGpuMs = ctx.fallbackGpuMs;
        uint64_t tEnd = 0;
        if (hasGpuTs) {
            uint64_t t0 = m_timestampMapped[ctx.index * 2 + 0];
            uint64_t t1 = m_timestampMapped[ctx.index * 2 + 1];
            if (t1 > t0) {
                double measured = static_cast<double>(t1 - t0) * invFreqMs;
                if (measured > 0.0 && measured < 250.0) {
                    presentGpuMs = measured;
                    tEnd = t1;
                }
            }
        }

        double totalFrameGpuMs = presentGpuMs;
        if (ctx.includeUpload) {
            totalFrameGpuMs += m_lastUploadGpuMs;
        }
        if (ctx.isInterpolated) {
            totalFrameGpuMs += m_lastRifeGpuMs;
        }

        double pipeMs = -1.0;
        if (ctx.arrivalTimeSec > 0.0) {
            double submitPipeMs = (ctx.presentSubmitSec - ctx.arrivalTimeSec) * 1000.0;
            pipeMs = submitPipeMs;
            if (m_hasClockCalibration && tEnd > 0) {
                double gpuDoneSec = GpuTickToSeconds(tEnd);
                double gpuPipeMs = (gpuDoneSec - ctx.arrivalTimeSec) * 1000.0;
                if (gpuPipeMs > 0.0 && gpuPipeMs < 500.0) {
                    pipeMs = std::max(pipeMs, gpuPipeMs);
                }
            } else if (ctx.isInterpolated && m_lastRifeGpuMs > 0.0) {
                pipeMs = std::max(pipeMs, submitPipeMs + m_lastRifeGpuMs + presentGpuMs);
            }
        }

        std::lock_guard<std::mutex> mlk(m_metricsMutex);
        m_gpuTotalMs = (m_gpuTotalMs == 0.0) ? totalFrameGpuMs : (m_gpuTotalMs * 0.85 + totalFrameGpuMs * 0.15);
        if (pipeMs > 0.0 && pipeMs < 500.0) {
            m_captureToPresentMs = (m_captureToPresentMs == 0.0)
                ? pipeMs
                : (m_captureToPresentMs * 0.85 + pipeMs * 0.15);
        }
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Renderer::GetCpuDesc(uint32_t index) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = m_srvUavHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * m_srvUavDescSize;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Renderer::GetGpuDesc(uint32_t index) const {
    D3D12_GPU_DESCRIPTOR_HANDLE h = m_srvUavHeap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(index) * m_srvUavDescSize;
    return h;
}

void D3D12Renderer::Transition(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    cmd->ResourceBarrier(1, &b);
}

void D3D12Renderer::UavBarrier(ID3D12GraphicsCommandList* cmd, ID3D12Resource* res) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    cmd->ResourceBarrier(1, &b);
}

void D3D12Renderer::RecordUploadAndConvert(
    ID3D12GraphicsCommandList* cmd,
    uint32_t& descCursor,
    uint32_t& cbCursor,
    const RawVideoFrame& frame,
    const SD_RenderSettings& settings,
    ID3D12Resource* dstColorTex)
{
    // Wait only if previous CPU->GPU raw upload copy is still in flight (~0.1ms)
    WaitForFenceValue(m_lastUploadFence);

    const uint32_t w = frame.width;
    const uint32_t h = frame.height;

    if (frame.format == CaptureFrameFormat::NV12) {
        const uint32_t yRowPitch = AlignUp(w, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint32_t uvRowPitch = AlignUp(w, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint64_t uvOffset = AlignUp64(static_cast<uint64_t>(yRowPitch) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
        const uint64_t totalBytes = uvOffset + static_cast<uint64_t>(uvRowPitch) * (h / 2);
        EnsureUploadBuffer(m_frameUpload, totalBytes);

        const uint32_t srcStride = frame.stride ? frame.stride : w;
        const uint8_t* srcY = frame.data;
        const uint8_t* srcUV = frame.data + static_cast<size_t>(srcStride) * h;

        for (uint32_t row = 0; row < h; ++row) {
            memcpy(m_frameUpload.mapped + static_cast<size_t>(row) * yRowPitch,
                   srcY + static_cast<size_t>(row) * srcStride, w);
        }
        for (uint32_t row = 0; row < h / 2; ++row) {
            memcpy(m_frameUpload.mapped + uvOffset + static_cast<size_t>(row) * uvRowPitch,
                   srcUV + static_cast<size_t>(row) * srcStride, w);
        }

        Transition(cmd, m_yPlaneTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        Transition(cmd, m_uvPlaneTex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);

        D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
        srcLoc.pResource = m_frameUpload.buffer.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Offset = 0;
        srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8_UNORM, w, h, 1, yRowPitch };
        dstLoc.pResource = m_yPlaneTex.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        srcLoc.PlacedFootprint.Offset = uvOffset;
        srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8_UNORM, w / 2, h / 2, 1, uvRowPitch };
        dstLoc.pResource = m_uvPlaneTex.Get();
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

        Transition(cmd, m_yPlaneTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(cmd, m_uvPlaneTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        // Compute NV12 -> RGBA8
        uint32_t srvBase = descCursor;
        D3D12_SHADER_RESOURCE_VIEW_DESC srvY{};
        srvY.Format = DXGI_FORMAT_R8_UNORM;
        srvY.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srvY.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srvY.Texture2D.MipLevels = 1;
        m_device->CreateShaderResourceView(m_yPlaneTex.Get(), &srvY, GetCpuDesc(descCursor++));

        D3D12_SHADER_RESOURCE_VIEW_DESC srvUV = srvY;
        srvUV.Format = DXGI_FORMAT_R8G8_UNORM;
        m_device->CreateShaderResourceView(m_uvPlaneTex.Get(), &srvUV, GetCpuDesc(descCursor++));

        uint32_t uavSlot = descCursor++;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        m_device->CreateUnorderedAccessView(dstColorTex, nullptr, &uav, GetCpuDesc(uavSlot));

        ColorConversionCB cb{ w, h, static_cast<uint32_t>(settings.colorRange == SD_RANGE_FULL),
                              static_cast<uint32_t>(settings.colorMatrix == SD_MATRIX_BT601), 0, {} };
        memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
        D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
        cbCursor += 256;

        Transition(cmd, dstColorTex, kShaderResourceAll, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->SetComputeRootSignature(m_computeRootSig.Get());
        cmd->SetPipelineState(m_convertNV12Pso.Get());
        cmd->SetComputeRootConstantBufferView(0, cbAddr);
        cmd->SetComputeRootDescriptorTable(1, GetGpuDesc(srvBase));
        cmd->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
        cmd->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
        Transition(cmd, dstColorTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderResourceAll);
    }
    else if (frame.format == CaptureFrameFormat::YUY2) {
        const uint32_t rowBytes = w * 2;
        const uint32_t dstPitch = AlignUp(rowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        const uint64_t totalBytes = static_cast<uint64_t>(dstPitch) * h;
        EnsureUploadBuffer(m_frameUpload, totalBytes);

        const uint32_t srcStride = frame.stride ? frame.stride : rowBytes;
        for (uint32_t row = 0; row < h; ++row) {
            memcpy(m_frameUpload.mapped + static_cast<size_t>(row) * dstPitch,
                   frame.data + static_cast<size_t>(row) * srcStride, rowBytes);
        }

        Transition(cmd, m_yuy2Tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
        srcLoc.pResource = m_frameUpload.buffer.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w / 2, h, 1, dstPitch };
        dstLoc.pResource = m_yuy2Tex.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        Transition(cmd, m_yuy2Tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        uint32_t srvBase = descCursor;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        m_device->CreateShaderResourceView(m_yuy2Tex.Get(), &srv, GetCpuDesc(descCursor++));
        m_device->CreateShaderResourceView(m_yuy2Tex.Get(), &srv, GetCpuDesc(descCursor++));

        uint32_t uavSlot = descCursor++;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        m_device->CreateUnorderedAccessView(dstColorTex, nullptr, &uav, GetCpuDesc(uavSlot));

        ColorConversionCB cb{ w, h, static_cast<uint32_t>(settings.colorRange == SD_RANGE_FULL),
                              static_cast<uint32_t>(settings.colorMatrix == SD_MATRIX_BT601), 0, {} };
        memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
        D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
        cbCursor += 256;

        Transition(cmd, dstColorTex, kShaderResourceAll, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->SetComputeRootSignature(m_computeRootSig.Get());
        cmd->SetPipelineState(m_convertYUY2Pso.Get());
        cmd->SetComputeRootConstantBufferView(0, cbAddr);
        cmd->SetComputeRootDescriptorTable(1, GetGpuDesc(srvBase));
        cmd->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
        cmd->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
        Transition(cmd, dstColorTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderResourceAll);
    }
    else {
        // BGRA / RGB32 direct upload -> copy into dstColorTex (swap R/B via CPU or upload directly)
        const uint32_t rowBytes = w * 4;
        const uint32_t dstPitch = AlignUp(rowBytes, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
        EnsureUploadBuffer(m_frameUpload, static_cast<uint64_t>(dstPitch) * h);
        const uint32_t srcStride = frame.stride ? frame.stride : rowBytes;

        for (uint32_t row = 0; row < h; ++row) {
            const uint8_t* srcRow = frame.data + static_cast<size_t>(row) * srcStride;
            uint8_t* dstRow = m_frameUpload.mapped + static_cast<size_t>(row) * dstPitch;
            for (uint32_t x = 0; x < w; ++x) {
                dstRow[x * 4 + 0] = srcRow[x * 4 + 2]; // R
                dstRow[x * 4 + 1] = srcRow[x * 4 + 1]; // G
                dstRow[x * 4 + 2] = srcRow[x * 4 + 0]; // B
                dstRow[x * 4 + 3] = 255;
            }
        }

        Transition(cmd, dstColorTex, kShaderResourceAll, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{}, dstLoc{};
        srcLoc.pResource = m_frameUpload.buffer.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1, dstPitch };
        dstLoc.pResource = dstColorTex;
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmd->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        Transition(cmd, dstColorTex, D3D12_RESOURCE_STATE_COPY_DEST, kShaderResourceAll);
    }
}

void D3D12Renderer::RecordTestPattern(
    ID3D12GraphicsCommandList* cmd,
    uint32_t& descCursor,
    uint32_t& cbCursor,
    float timeSec,
    ID3D12Resource* dstColorTex)
{
    uint32_t uavSlot = descCursor++;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    m_device->CreateUnorderedAccessView(dstColorTex, nullptr, &uav, GetCpuDesc(uavSlot));

    TestPatternCB cb{ m_sourceWidth, m_sourceHeight, timeSec, 0.0f };
    memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
    D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
    cbCursor += 256;

    Transition(cmd, dstColorTex, kShaderResourceAll, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmd->SetComputeRootSignature(m_computeRootSig.Get());
    cmd->SetPipelineState(m_testPatternPso.Get());
    cmd->SetComputeRootConstantBufferView(0, cbAddr);
    cmd->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
    cmd->Dispatch((m_sourceWidth + 15) / 16, (m_sourceHeight + 15) / 16, 1);
    Transition(cmd, dstColorTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderResourceAll);
}

bool D3D12Renderer::RunRifeInterpolation(
    ID3D12Resource* prevTex,
    ID3D12Resource* currTex,
    ID3D12Resource* outInterpTex,
    const SD_RenderSettings& settings,
    double* outRifeMs)
{
    if (!m_rife.IsReady() || !prevTex || !currTex || !outInterpTex) return false;

    uint32_t validW = m_sourceWidth;
    uint32_t validH = m_sourceHeight;
    if (settings.rifeQuality == SD_RIFE_QUALITY_FAST) {
        validW = std::max(64u, (m_sourceWidth * 2) / 3);  // 1920 -> 1280
        validH = std::max(64u, (m_sourceHeight * 2) / 3); // 1080 -> 720
    } else if (settings.rifeQuality == SD_RIFE_QUALITY_PERF) {
        validW = std::max(64u, m_sourceWidth / 2);        // 1920 -> 960
        validH = std::max(64u, m_sourceHeight / 2);       // 1080 -> 540
    }
    const uint32_t tensorW = AlignUp(validW, 64u);
    const uint32_t tensorH = AlignUp(validH, 64u);

    if (m_rife.GetTensorWidth() != tensorW || m_rife.GetTensorHeight() != tensorH) {
        FlushGpu();
    }
    if (!m_rife.EnsureBuffers(tensorW, tensorH)) {
        return false;
    }

    double tStart = NowSeconds();

    uint32_t rifeSlot = m_rifeTimingIndex;
    m_rifeTimingIndex = (m_rifeTimingIndex + 1) % kRifeQueryRingCount;
    if (m_rifeTimings[rifeSlot].pending) {
        WaitForFenceValue(m_rifeTimings[rifeSlot].fenceValue);
        HarvestCompletedTimings();
    }

    // 1. GPU Pack prevTex -> img0Buffer and currTex -> img1Buffer (zero CPU copy!)
    {
        auto& ctx = BeginCommandList();
        uint32_t descCursor = ctx.descBase;
        uint32_t cbCursor = ctx.cbOffset;

        if (m_timestampHeap && m_timestampReadback) {
            const uint32_t qStart = kRifeQueryBase + rifeSlot * 2;
            m_cmdList->EndQuery(m_timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qStart);
            m_cmdList->ResolveQueryData(
                m_timestampHeap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                qStart,
                1,
                m_timestampReadback.Get(),
                static_cast<UINT64>(qStart) * sizeof(uint64_t));
        }

        TensorPackCB cb{
            m_sourceWidth, m_sourceHeight,
            tensorW, tensorH,
            m_rife.IsFp16() ? 1u : 0u,
            validW, validH, 0u
        };
        memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
        D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
        cbCursor += 256;

        auto dispatchPack = [&](ID3D12Resource* srcTex, ID3D12Resource* dstBuf) {
            uint32_t srvBase = descCursor;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(srcTex, &srv, GetCpuDesc(descCursor++));
            m_device->CreateShaderResourceView(srcTex, &srv, GetCpuDesc(descCursor++));

            uint32_t uavSlot = descCursor++;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R32_TYPELESS;
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer.NumElements = static_cast<UINT>(m_rife.GetTensorByteSize() / 4ull);
            uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            m_device->CreateUnorderedAccessView(dstBuf, nullptr, &uav, GetCpuDesc(uavSlot));

            m_cmdList->SetComputeRootSignature(m_computeRootSig.Get());
            m_cmdList->SetPipelineState(m_packTensorPso.Get());
            m_cmdList->SetComputeRootConstantBufferView(0, cbAddr);
            m_cmdList->SetComputeRootDescriptorTable(1, GetGpuDesc(srvBase));
            m_cmdList->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
            m_cmdList->Dispatch(((tensorW / 2) + 15) / 16, (tensorH + 15) / 16, 1);
            UavBarrier(m_cmdList.Get(), dstBuf);
        };

        dispatchPack(prevTex, m_rife.GetInput0Buffer());
        dispatchPack(currTex, m_rife.GetInput1Buffer());
        ExecuteCommandList(ctx);
    }

    // 2. Run RIFE ONNX on DirectML directly on the same ID3D12CommandQueue (zero copy!)
    if (!m_rife.Run(nullptr)) {
        return false;
    }

    // 3. GPU Unpack outBuffer -> outInterpTex (zero CPU copy!)
    {
        auto& ctx = BeginCommandList();
        uint32_t descCursor = ctx.descBase;
        uint32_t cbCursor = ctx.cbOffset;

        TensorPackCB cb{
            m_sourceWidth, m_sourceHeight,
            tensorW, tensorH,
            m_rife.IsFp16() ? 1u : 0u,
            validW, validH, 0u
        };
        memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
        D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
        cbCursor += 256;

        Transition(m_cmdList.Get(), m_rife.GetOutputBuffer(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(m_cmdList.Get(), outInterpTex,
            kShaderResourceAll, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        uint32_t srvBase = descCursor;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = static_cast<UINT>(m_rife.GetTensorByteSize() / 4ull);
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        m_device->CreateShaderResourceView(m_rife.GetOutputBuffer(), &srv, GetCpuDesc(descCursor++));
        m_device->CreateShaderResourceView(m_rife.GetOutputBuffer(), &srv, GetCpuDesc(descCursor++));

        uint32_t uavSlot = descCursor++;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        m_device->CreateUnorderedAccessView(outInterpTex, nullptr, &uav, GetCpuDesc(uavSlot));

        m_cmdList->SetComputeRootSignature(m_computeRootSig.Get());
        m_cmdList->SetPipelineState(m_unpackTensorPso.Get());
        m_cmdList->SetComputeRootConstantBufferView(0, cbAddr);
        m_cmdList->SetComputeRootDescriptorTable(1, GetGpuDesc(srvBase));
        m_cmdList->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
        m_cmdList->Dispatch((m_sourceWidth + 15) / 16, (m_sourceHeight + 15) / 16, 1);

        Transition(m_cmdList.Get(), outInterpTex,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderResourceAll);
        Transition(m_cmdList.Get(), m_rife.GetOutputBuffer(),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (m_timestampHeap && m_timestampReadback) {
            const uint32_t qEnd = kRifeQueryBase + rifeSlot * 2 + 1;
            m_cmdList->EndQuery(m_timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, qEnd);
            m_cmdList->ResolveQueryData(
                m_timestampHeap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                qEnd,
                1,
                m_timestampReadback.Get(),
                static_cast<UINT64>(qEnd) * sizeof(uint64_t));
        }

        uint64_t fv = ExecuteCommandList(ctx);
        m_rifeTimings[rifeSlot].fenceValue = fv;
        m_rifeTimings[rifeSlot].pending = true;

        // Only sync on CPU in 30->60 mode where we present immediately on the same thread;
        // in 60->120 mode, leave GPU pipelined on the shared FIFO queue so the 120Hz pacing thread never stalls!
        if (settings.interpolationMode != SD_INTERP_60_TO_120) {
            WaitForFenceValue(fv);
            HarvestCompletedTimings();
        }
    }

    if (outRifeMs) {
        *outRifeMs = (m_lastRifeGpuMs > 0.0) ? m_lastRifeGpuMs : ((NowSeconds() - tStart) * 1000.0);
    }
    return true;
}

bool D3D12Renderer::PresentTexture(
    ID3D12Resource* srcTex,
    const SD_RenderSettings& settings,
    bool isInterpolated,
    bool isDuplicate,
    bool includeUpload,
    double arrivalTimeSec)
{
    if (!m_swapChain || !srcTex || m_sourceWidth == 0 || m_sourceHeight == 0) return false;

    if (m_swapChainWaitable && settings.displaySyncEnabled != 0) {
        WaitForSingleObject(m_swapChainWaitable, 8);
    }

    double tGpuStart = NowSeconds();
    auto& ctx = BeginCommandList();
    uint32_t descCursor = ctx.descBase;
    uint32_t cbCursor = ctx.cbOffset;

    ID3D12Resource* presentSrc = srcTex;
    uint32_t outW = m_sourceWidth;
    uint32_t outH = m_sourceHeight;
    float presentSharpness = settings.sharpness;

    // Optional hardware-agnostic AMD FSR 1.0 (EASU + RCAS) spatial upscaling
    uint32_t targetUpscaleW = 0, targetUpscaleH = 0;
    if (settings.upscalingMode == SD_UPSCALE_FSR_1440P) {
        targetUpscaleW = 2560;
        targetUpscaleH = 1440;
    } else if (settings.upscalingMode == SD_UPSCALE_FSR_4K) {
        targetUpscaleW = 3840;
        targetUpscaleH = 2160;
    }

    if (targetUpscaleW > m_sourceWidth && targetUpscaleH > m_sourceHeight) {
        EnsureUpscaleResources(targetUpscaleW, targetUpscaleH);
        outW = targetUpscaleW;
        outH = targetUpscaleH;

        // Pass 1: FSR 1.0 EASU (12-tap Edge-Adaptive Spatial Upsampling)
        {
            uint32_t srvBase = descCursor;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(srcTex, &srv, GetCpuDesc(descCursor++));
            m_device->CreateShaderResourceView(srcTex, &srv, GetCpuDesc(descCursor++));

            uint32_t uavSlot = descCursor++;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            m_device->CreateUnorderedAccessView(m_fsrEasuTex.Get(), nullptr, &uav, GetCpuDesc(uavSlot));

            FsrCB cb{ m_sourceWidth, m_sourceHeight, outW, outH, 0.0f, {} };
            memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
            D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
            cbCursor += 256;

            Transition(m_cmdList.Get(), m_fsrEasuTex.Get(), kShaderResourceAll, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_cmdList->SetComputeRootSignature(m_computeRootSig.Get());
            m_cmdList->SetPipelineState(m_fsrEasuPso.Get());
            m_cmdList->SetComputeRootConstantBufferView(0, cbAddr);
            m_cmdList->SetComputeRootDescriptorTable(1, GetGpuDesc(srvBase));
            m_cmdList->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
            m_cmdList->Dispatch((outW + 15) / 16, (outH + 15) / 16, 1);
            Transition(m_cmdList.Get(), m_fsrEasuTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderResourceAll);
        }

        // Pass 2: FSR 1.0 RCAS (Robust Contrast-Adaptive Sharpening)
        // Always apply subtle default RCAS (0.35 + user sharpness) when FSR upscaling is active
        float rcasStrength = std::clamp(0.35f + settings.sharpness * 1.3f, 0.0f, 1.0f);
        {
            uint32_t srvBase = descCursor;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D.MipLevels = 1;
            m_device->CreateShaderResourceView(m_fsrEasuTex.Get(), &srv, GetCpuDesc(descCursor++));
            m_device->CreateShaderResourceView(m_fsrEasuTex.Get(), &srv, GetCpuDesc(descCursor++));

            uint32_t uavSlot = descCursor++;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
            uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            m_device->CreateUnorderedAccessView(m_fsrRcasTex.Get(), nullptr, &uav, GetCpuDesc(uavSlot));

            FsrCB cb{ outW, outH, outW, outH, rcasStrength, {} };
            memcpy(m_cbMapped + cbCursor, &cb, sizeof(cb));
            D3D12_GPU_VIRTUAL_ADDRESS cbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
            cbCursor += 256;

            Transition(m_cmdList.Get(), m_fsrRcasTex.Get(), kShaderResourceAll, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_cmdList->SetComputeRootSignature(m_computeRootSig.Get());
            m_cmdList->SetPipelineState(m_fsrRcasPso.Get());
            m_cmdList->SetComputeRootConstantBufferView(0, cbAddr);
            m_cmdList->SetComputeRootDescriptorTable(1, GetGpuDesc(srvBase));
            m_cmdList->SetComputeRootDescriptorTable(2, GetGpuDesc(uavSlot));
            m_cmdList->Dispatch((outW + 15) / 16, (outH + 15) / 16, 1);
            Transition(m_cmdList.Get(), m_fsrRcasTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderResourceAll);
        }

        presentSrc = m_fsrRcasTex.Get();
        presentSharpness = 0.0f; // RCAS already sharpened at target resolution
    }

    // Aspect-fit present quad onto swapchain backbuffer
    uint32_t bbIdx = m_swapChain->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = m_backBuffers[bbIdx].Get();
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(bbIdx) * m_rtvDescSize;

    Transition(m_cmdList.Get(), bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);

    const float clearColor[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    m_cmdList->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
    m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(m_viewportWidth), static_cast<float>(m_viewportHeight), 0.0f, 1.0f };
    D3D12_RECT scissor{ 0, 0, static_cast<LONG>(m_viewportWidth), static_cast<LONG>(m_viewportHeight) };
    m_cmdList->RSSetViewports(1, &vp);
    m_cmdList->RSSetScissorRects(1, &scissor);

    float srcAspect = static_cast<float>(outW) / static_cast<float>(std::max(1u, outH));
    float dstAspect = static_cast<float>(m_viewportWidth) / static_cast<float>(std::max(1u, m_viewportHeight));
    float scaleX = 1.0f, scaleY = 1.0f;
    if (dstAspect > srcAspect) {
        scaleX = srcAspect / dstAspect;
    } else {
        scaleY = dstAspect / srcAspect;
    }

    PresentCB pcb{ scaleX, scaleY, presentSharpness, 0.0f,
                   1.0f / static_cast<float>(outW), 1.0f / static_cast<float>(outH), {} };
    memcpy(m_cbMapped + cbCursor, &pcb, sizeof(pcb));
    D3D12_GPU_VIRTUAL_ADDRESS pcbAddr = m_cbUploadBuffer->GetGPUVirtualAddress() + cbCursor;
    cbCursor += 256;

    uint32_t srvSlot = descCursor++;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    m_device->CreateShaderResourceView(presentSrc, &srv, GetCpuDesc(srvSlot));

    m_cmdList->SetGraphicsRootSignature(m_presentRootSig.Get());
    m_cmdList->SetPipelineState(m_presentPso.Get());
    m_cmdList->SetGraphicsRootConstantBufferView(0, pcbAddr);
    m_cmdList->SetGraphicsRootDescriptorTable(1, GetGpuDesc(srvSlot));
    m_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_cmdList->DrawInstanced(4, 1, 0, 0);

    Transition(m_cmdList.Get(), bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);

    uint64_t fv = ExecuteCommandList(ctx);
    if (settings.interpolationMode != SD_INTERP_60_TO_120) {
        WaitForFenceValue(fv);
    }
    double cpuGpuMs = (NowSeconds() - tGpuStart) * 1000.0;

    UINT syncInterval = (settings.displaySyncEnabled != 0) ? 1u : 0u;
    HRESULT hr = m_swapChain->Present(syncInterval, 0);
    if (FAILED(hr)) {
        std::lock_guard<std::mutex> lk(m_metricsMutex);
        m_droppedFrames++;
        return false;
    }

    ctx.timingKind = CmdTimingKind::Present;
    ctx.timingPending = true;
    ctx.isInterpolated = isInterpolated;
    ctx.includeUpload = includeUpload;
    ctx.arrivalTimeSec = arrivalTimeSec;
    ctx.presentSubmitSec = NowSeconds();
    ctx.fallbackGpuMs = cpuGpuMs;

    HarvestCompletedTimings();
    RecordDisplayTick(isInterpolated, isDuplicate, outW, outH);
    return true;
}

void D3D12Renderer::SampleRawLumaGrid(const RawVideoFrame& frame, std::array<float, kLumaGridCount>& outGrid) const {
    const uint32_t w = frame.width;
    const uint32_t h = frame.height;
    const uint32_t stride = frame.stride ? frame.stride :
        (frame.format == CaptureFrameFormat::NV12 ? w : (frame.format == CaptureFrameFormat::YUY2 ? w * 2 : w * 4));

    for (uint32_t gy = 0; gy < 9; ++gy) {
        uint32_t y = ((gy * 2 + 1) * h) / 18;
        const uint8_t* row = frame.data + static_cast<size_t>(std::min(y, h - 1)) * stride;
        for (uint32_t gx = 0; gx < 16; ++gx) {
            uint32_t x = ((gx * 2 + 1) * w) / 32;
            x = std::min(x, w - 1);
            float luma = 0.0f;
            if (frame.format == CaptureFrameFormat::NV12) {
                luma = static_cast<float>(row[x]);
            } else if (frame.format == CaptureFrameFormat::YUY2) {
                luma = static_cast<float>(row[x * 2]);
            } else {
                const uint8_t* px = row + x * 4;
                luma = 0.0722f * px[0] + 0.7152f * px[1] + 0.2126f * px[2];
            }
            outGrid[gy * 16 + gx] = luma;
        }
    }
}

float D3D12Renderer::MeanAbsDiff(const std::array<float, kLumaGridCount>& a, const std::array<float, kLumaGridCount>& b) {
    float sum = 0.0f;
    for (size_t i = 0; i < kLumaGridCount; ++i) {
        sum += std::fabs(a[i] - b[i]);
    }
    return sum / static_cast<float>(kLumaGridCount);
}

void D3D12Renderer::IngestRawFrame(const RawVideoFrame& frame) {
    if (!frame.data || frame.width == 0 || frame.height == 0) return;

    SD_RenderSettings settings{};
    {
        std::lock_guard<std::mutex> lk(m_settingsMutex);
        settings = m_settings;
    }

    std::wstring fmtLabel = L"NV12";
    if (frame.format == CaptureFrameFormat::YUY2) fmtLabel = L"YUY2";
    else if (frame.format == CaptureFrameFormat::BGRA || frame.format == CaptureFrameFormat::RGB32) fmtLabel = L"BGRA";
    if (frame.isMJPEGDecoded) fmtLabel += L" (MJPEG)";

    RecordCaptureTick(frame.arrivalTimeSec, frame.width, frame.height, fmtLabel);

    while (m_pacingWantsGpu.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::lock_guard<std::mutex> gpuLk(m_gpuMutex);
    if (!m_device) return;

    if (settings.interpolationMode != m_lastInterpMode) {
        m_lastInterpMode = settings.interpolationMode;
        m_hasUniqueHistory = false;
        m_lastUniqueColorIndex = -1;
        m_uniqueRunLength = 0;
        m_pendingReal30to60Idx = -1;
        m_pendingReal30to60DeadlineSec = 0.0;
        m_pendingReal30to60ArrivalSec = 0.0;
        m_lastRifeGpuMs = 0.0;
        {
            std::lock_guard<std::mutex> mlk(m_metricsMutex);
            m_gpuTotalMs = 0.0;
            m_interpMs = 0.0;
            m_captureToPresentMs = 0.0;
        }
        std::lock_guard<std::mutex> hlk(m_handoffMutex);
        m_handoff.phase = HandoffSlot::Phase::Idle;
        m_handoff.arrivalTimeSec = 0.0;
    }

    EnsureSourceResources(frame.width, frame.height);

    // Mode 1: Native Ultra-Low-Latency (No interpolation)
    if (settings.interpolationMode == SD_INTERP_OFF || !m_rife.IsReady()) {
        uint32_t slot = m_colorRingIndex;
        m_colorRingIndex = (m_colorRingIndex + 1) % kColorRingCount;
        ID3D12Resource* dstTex = m_colorRing[slot].Get();

        auto& ctx = BeginCommandList();
        uint32_t descCursor = ctx.descBase;
        uint32_t cbCursor = ctx.cbOffset;
        RecordUploadAndConvert(m_cmdList.Get(), descCursor, cbCursor, frame, settings, dstTex);
        ctx.timingKind = CmdTimingKind::Upload;
        ctx.timingPending = true;
        m_lastUploadFence = ExecuteCommandList(ctx);

        PresentTexture(dstTex, settings, false, false, true, frame.arrivalTimeSec);
        return;
    }

    // Mode 2: 30 -> 60 fps RIFE DirectML (Duplicate-aware for 30fps-in-60Hz HDMI + native 30Hz fallback)
    if (settings.interpolationMode == SD_INTERP_30_TO_60) {
        std::array<float, kLumaGridCount> samples{};
        SampleRawLumaGrid(frame, samples);
        float diffVsLastUnique = m_hasUniqueHistory ? MeanAbsDiff(samples, m_lastUniqueLuma) : 255.0f;
        float diffVsLastFrame  = m_hasUniqueHistory ? MeanAbsDiff(samples, m_lastFrameLuma)  : 255.0f;
        m_lastFrameLuma = samples;

        bool isDuplicate = m_hasUniqueHistory && (diffVsLastUnique < 1.35f || diffVsLastFrame < 1.15f);
        bool isSceneCut  = diffVsLastUnique > 42.0f;

        if (isDuplicate) {
            m_uniqueRunLength = 0;
            m_pendingReal30to60DeadlineSec = 0.0;
            bool hasPendingReal = (m_pendingReal30to60Idx >= 0);
            int32_t realIdx = hasPendingReal ? m_pendingReal30to60Idx : m_lastUniqueColorIndex;
            double realArrivalSec = hasPendingReal ? m_pendingReal30to60ArrivalSec : 0.0;
            m_pendingReal30to60Idx = -1;
            m_pendingReal30to60ArrivalSec = 0.0;
            if (realIdx >= 0) {
                PresentTexture(m_colorRing[realIdx].Get(), settings, false, true, false, realArrivalSec);
            }
            return;
        }

        // New unique frame
        m_uniqueRunLength++;
        m_pendingReal30to60DeadlineSec = 0.0;
        m_pendingReal30to60ArrivalSec = 0.0;

        uint32_t nextIdx = (m_colorRingIndex + 1) % kColorRingCount;
        if (static_cast<int32_t>(nextIdx) == m_lastUniqueColorIndex) {
            nextIdx = (nextIdx + 1) % kColorRingCount;
        }
        m_colorRingIndex = nextIdx;
        ID3D12Resource* currTex = m_colorRing[nextIdx].Get();
        ID3D12Resource* prevTex = (m_lastUniqueColorIndex >= 0) ? m_colorRing[m_lastUniqueColorIndex].Get() : nullptr;

        m_lastUniqueLuma = samples;
        m_hasUniqueHistory = true;
        m_lastUniqueColorIndex = static_cast<int32_t>(nextIdx);

        {
            auto& ctx = BeginCommandList();
            uint32_t descCursor = ctx.descBase;
            uint32_t cbCursor = ctx.cbOffset;
            RecordUploadAndConvert(m_cmdList.Get(), descCursor, cbCursor, frame, settings, currTex);
            ctx.timingKind = CmdTimingKind::Upload;
            ctx.timingPending = true;
            m_lastUploadFence = ExecuteCommandList(ctx);
        }

        bool native60Passthrough = (m_uniqueRunLength >= 4);
        ID3D12Resource* texToShow = currTex;
        bool didInterp = false;

        if (!native60Passthrough && !isSceneCut && prevTex) {
            uint32_t outIdx = m_interpRingIndex;
            m_interpRingIndex = (m_interpRingIndex + 1) % kInterpRingCount;
            ID3D12Resource* interpOut = m_interpRing[outIdx].Get();

            if (RunRifeInterpolation(prevTex, currTex, interpOut, settings, nullptr)) {
                texToShow = interpOut;
                didInterp = true;
                m_pendingReal30to60Idx = static_cast<int32_t>(nextIdx);
                m_pendingReal30to60DeadlineSec = NowSeconds() + 0.0165;
                m_pendingReal30to60ArrivalSec = frame.arrivalTimeSec;
            }
        } else {
            m_pendingReal30to60Idx = -1;
            m_pendingReal30to60ArrivalSec = 0.0;
        }

        PresentTexture(texToShow, settings, didInterp, false, true, frame.arrivalTimeSec);
        return;
    }

    // Mode 3: 60 -> 120 fps RIFE DirectML (Handoff to 120Hz pacing thread)
    {
        std::array<float, kLumaGridCount> samples{};
        SampleRawLumaGrid(frame, samples);
        float diff = m_hasUniqueHistory ? MeanAbsDiff(samples, m_lastUniqueLuma) : 255.0f;
        bool isSceneCut = diff > 45.0f;
        m_lastUniqueLuma = samples;
        m_hasUniqueHistory = true;

        int32_t prevIdx = m_lastUniqueColorIndex;
        uint32_t currIdx = m_colorRingIndex;
        m_colorRingIndex = (m_colorRingIndex + 1) % kColorRingCount;
        m_lastUniqueColorIndex = static_cast<int32_t>(currIdx);

        ID3D12Resource* currTex = m_colorRing[currIdx].Get();
        ID3D12Resource* prevTex = (prevIdx >= 0 && prevIdx != static_cast<int32_t>(currIdx))
            ? m_colorRing[prevIdx].Get() : nullptr;

        {
            auto& ctx = BeginCommandList();
            uint32_t descCursor = ctx.descBase;
            uint32_t cbCursor = ctx.cbOffset;
            RecordUploadAndConvert(m_cmdList.Get(), descCursor, cbCursor, frame, settings, currTex);
            ctx.timingKind = CmdTimingKind::Upload;
            ctx.timingPending = true;
            m_lastUploadFence = ExecuteCommandList(ctx);
        }

        int32_t publishedInterpIdx = -1;
        if (!isSceneCut && prevTex) {
            uint32_t outIdx = m_interpRingIndex;
            m_interpRingIndex = (m_interpRingIndex + 1) % kInterpRingCount;
            if (RunRifeInterpolation(prevTex, currTex, m_interpRing[outIdx].Get(), settings, nullptr)) {
                publishedInterpIdx = static_cast<int32_t>(outIdx);
            }
        }

        std::lock_guard<std::mutex> hlk(m_handoffMutex);
        m_handoff.realIdx = static_cast<int32_t>(currIdx);
        m_handoff.interpIdx = publishedInterpIdx;
        m_handoff.arrivalTimeSec = frame.arrivalTimeSec;
        m_handoff.phase = (publishedInterpIdx >= 0)
            ? HandoffSlot::Phase::ShowInterpolated
            : HandoffSlot::Phase::ShowReal;
    }
}

void D3D12Renderer::IngestTestPatternFrame(float timeSec, bool isDuplicateSlot, double arrivalTimeSec) {
    SD_RenderSettings settings{};
    {
        std::lock_guard<std::mutex> lk(m_settingsMutex);
        settings = m_settings;
    }

    RecordCaptureTick(arrivalTimeSec, 1920, 1080, L"GPU Pattern");

    while (m_pacingWantsGpu.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::lock_guard<std::mutex> gpuLk(m_gpuMutex);
    if (!m_device) return;

    if (settings.interpolationMode != m_lastInterpMode) {
        m_lastInterpMode = settings.interpolationMode;
        m_hasUniqueHistory = false;
        m_lastUniqueColorIndex = -1;
        m_uniqueRunLength = 0;
        m_pendingReal30to60Idx = -1;
        m_pendingReal30to60DeadlineSec = 0.0;
        m_pendingReal30to60ArrivalSec = 0.0;
        m_lastRifeGpuMs = 0.0;
        {
            std::lock_guard<std::mutex> mlk(m_metricsMutex);
            m_gpuTotalMs = 0.0;
            m_interpMs = 0.0;
            m_captureToPresentMs = 0.0;
        }
        std::lock_guard<std::mutex> hlk(m_handoffMutex);
        m_handoff.phase = HandoffSlot::Phase::Idle;
        m_handoff.arrivalTimeSec = 0.0;
    }

    EnsureSourceResources(1920, 1080);

    // Mode 1: Native 60fps
    if (settings.interpolationMode == SD_INTERP_OFF || !m_rife.IsReady()) {
        if (isDuplicateSlot && m_lastUniqueColorIndex >= 0) {
            PresentTexture(m_colorRing[m_lastUniqueColorIndex].Get(), settings, false, true, false, arrivalTimeSec);
            return;
        }
        uint32_t slot = m_colorRingIndex;
        m_colorRingIndex = (m_colorRingIndex + 1) % kColorRingCount;
        m_lastUniqueColorIndex = static_cast<int32_t>(slot);

        auto& ctx = BeginCommandList();
        uint32_t descCursor = ctx.descBase;
        uint32_t cbCursor = ctx.cbOffset;
        RecordTestPattern(m_cmdList.Get(), descCursor, cbCursor, timeSec, m_colorRing[slot].Get());
        ctx.timingKind = CmdTimingKind::Upload;
        ctx.timingPending = true;
        ExecuteCommandList(ctx);

        PresentTexture(m_colorRing[slot].Get(), settings, false, false, true, arrivalTimeSec);
        return;
    }

    // Mode 2: 30 -> 60 fps RIFE DirectML
    if (settings.interpolationMode == SD_INTERP_30_TO_60) {
        if (isDuplicateSlot) {
            m_uniqueRunLength = 0;
            m_pendingReal30to60DeadlineSec = 0.0;
            bool hasPendingReal = (m_pendingReal30to60Idx >= 0);
            int32_t realIdx = hasPendingReal ? m_pendingReal30to60Idx : m_lastUniqueColorIndex;
            double realArrivalSec = hasPendingReal ? m_pendingReal30to60ArrivalSec : 0.0;
            m_pendingReal30to60Idx = -1;
            m_pendingReal30to60ArrivalSec = 0.0;
            if (realIdx >= 0) {
                PresentTexture(m_colorRing[realIdx].Get(), settings, false, true, false, realArrivalSec);
            }
            return;
        }

        m_uniqueRunLength++;
        m_pendingReal30to60DeadlineSec = 0.0;
        m_pendingReal30to60ArrivalSec = 0.0;

        uint32_t nextIdx = (m_colorRingIndex + 1) % kColorRingCount;
        if (static_cast<int32_t>(nextIdx) == m_lastUniqueColorIndex) {
            nextIdx = (nextIdx + 1) % kColorRingCount;
        }
        m_colorRingIndex = nextIdx;
        ID3D12Resource* currTex = m_colorRing[nextIdx].Get();
        ID3D12Resource* prevTex = (m_lastUniqueColorIndex >= 0) ? m_colorRing[m_lastUniqueColorIndex].Get() : nullptr;
        m_lastUniqueColorIndex = static_cast<int32_t>(nextIdx);

        {
            auto& ctx = BeginCommandList();
            uint32_t descCursor = ctx.descBase;
            uint32_t cbCursor = ctx.cbOffset;
            RecordTestPattern(m_cmdList.Get(), descCursor, cbCursor, timeSec, currTex);
            ctx.timingKind = CmdTimingKind::Upload;
            ctx.timingPending = true;
            ExecuteCommandList(ctx);
        }

        bool native60Passthrough = (m_uniqueRunLength >= 4);
        ID3D12Resource* texToShow = currTex;
        bool didInterp = false;

        if (!native60Passthrough && prevTex) {
            uint32_t outIdx = m_interpRingIndex;
            m_interpRingIndex = (m_interpRingIndex + 1) % kInterpRingCount;
            ID3D12Resource* interpOut = m_interpRing[outIdx].Get();
            if (RunRifeInterpolation(prevTex, currTex, interpOut, settings, nullptr)) {
                texToShow = interpOut;
                didInterp = true;
                m_pendingReal30to60Idx = static_cast<int32_t>(nextIdx);
                m_pendingReal30to60DeadlineSec = NowSeconds() + 0.0165;
                m_pendingReal30to60ArrivalSec = arrivalTimeSec;
            }
        } else {
            m_pendingReal30to60Idx = -1;
            m_pendingReal30to60ArrivalSec = 0.0;
        }

        PresentTexture(texToShow, settings, didInterp, false, true, arrivalTimeSec);
        return;
    }

    // Mode 3: 60 -> 120 fps RIFE DirectML
    {
        int32_t prevIdx = m_lastUniqueColorIndex;
        uint32_t currIdx = m_colorRingIndex;
        m_colorRingIndex = (m_colorRingIndex + 1) % kColorRingCount;
        m_lastUniqueColorIndex = static_cast<int32_t>(currIdx);

        ID3D12Resource* currTex = m_colorRing[currIdx].Get();
        ID3D12Resource* prevTex = (prevIdx >= 0 && prevIdx != static_cast<int32_t>(currIdx))
            ? m_colorRing[prevIdx].Get() : nullptr;

        {
            auto& ctx = BeginCommandList();
            uint32_t descCursor = ctx.descBase;
            uint32_t cbCursor = ctx.cbOffset;
            RecordTestPattern(m_cmdList.Get(), descCursor, cbCursor, timeSec, currTex);
            ctx.timingKind = CmdTimingKind::Upload;
            ctx.timingPending = true;
            ExecuteCommandList(ctx);
        }

        int32_t publishedInterpIdx = -1;
        if (prevTex) {
            uint32_t outIdx = m_interpRingIndex;
            m_interpRingIndex = (m_interpRingIndex + 1) % kInterpRingCount;
            if (RunRifeInterpolation(prevTex, currTex, m_interpRing[outIdx].Get(), settings, nullptr)) {
                publishedInterpIdx = static_cast<int32_t>(outIdx);
            }
        }

        std::lock_guard<std::mutex> hlk(m_handoffMutex);
        m_handoff.realIdx = static_cast<int32_t>(currIdx);
        m_handoff.interpIdx = publishedInterpIdx;
        m_handoff.arrivalTimeSec = arrivalTimeSec;
        m_handoff.phase = (publishedInterpIdx >= 0)
            ? HandoffSlot::Phase::ShowInterpolated
            : HandoffSlot::Phase::ShowReal;
    }
}

void D3D12Renderer::PacingThreadProc() {
    timeBeginPeriod(1);
    HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);

    while (m_pacingRunning.load()) {
        SD_RenderSettings settings{};
        {
            std::lock_guard<std::mutex> lk(m_settingsMutex);
            settings = m_settings;
        }

        if (settings.interpolationMode == SD_INTERP_60_TO_120 && m_rife.IsReady()) {
            // 120Hz presentation cadence (8.333ms)
            LARGE_INTEGER due{};
            due.QuadPart = -83333LL; // 8.333 ms in 100ns units
            if (timer) {
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 20);
            } else {
                Sleep(8);
            }

            int32_t texIdx = -1;
            bool isInterp = false;
            bool includeUpload = false;
            double frameArrivalSec = 0.0;
            {
                std::lock_guard<std::mutex> hlk(m_handoffMutex);
                switch (m_handoff.phase) {
                case HandoffSlot::Phase::ShowInterpolated:
                    if (m_handoff.interpIdx >= 0) {
                        texIdx = m_handoff.interpIdx;
                        isInterp = true;
                        includeUpload = false;
                        frameArrivalSec = m_handoff.arrivalTimeSec;
                        m_handoff.phase = HandoffSlot::Phase::ShowReal;
                    } else if (m_handoff.realIdx >= 0) {
                        texIdx = m_handoff.realIdx;
                        isInterp = false;
                        includeUpload = true;
                        frameArrivalSec = m_handoff.arrivalTimeSec;
                        m_handoff.phase = HandoffSlot::Phase::Idle;
                    }
                    break;
                case HandoffSlot::Phase::ShowReal:
                    if (m_handoff.realIdx >= 0) {
                        texIdx = m_handoff.realIdx;
                        isInterp = false;
                        includeUpload = true;
                        frameArrivalSec = m_handoff.arrivalTimeSec;
                    }
                    m_handoff.phase = HandoffSlot::Phase::Idle;
                    break;
                case HandoffSlot::Phase::Idle:
                    if (m_handoff.realIdx >= 0) {
                        texIdx = m_handoff.realIdx;
                        isInterp = false;
                        includeUpload = false;
                        frameArrivalSec = 0.0; // Holding previous frame; don't corrupt pipeline latency
                    }
                    break;
                }
            }

            if (texIdx >= 0) {
                m_pacingWantsGpu.store(true, std::memory_order_release);
                std::lock_guard<std::mutex> gpuLk(m_gpuMutex);
                m_pacingWantsGpu.store(false, std::memory_order_release);
                ID3D12Resource* tex = isInterp ? m_interpRing[texIdx].Get() : m_colorRing[texIdx].Get();
                if (tex) {
                    PresentTexture(tex, settings, isInterp, false, includeUpload, frameArrivalSec);
                }
            }
        } else if (settings.interpolationMode == SD_INTERP_30_TO_60 && m_rife.IsReady()) {
            // Poll 30->60 native-30Hz fallback timer at 2ms granularity
            LARGE_INTEGER due{};
            due.QuadPart = -20000LL;
            if (timer) {
                SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                WaitForSingleObject(timer, 10);
            } else {
                Sleep(2);
            }

            std::lock_guard<std::mutex> gpuLk(m_gpuMutex);
            if (m_pendingReal30to60Idx >= 0 &&
                m_pendingReal30to60DeadlineSec > 0.0 &&
                NowSeconds() >= m_pendingReal30to60DeadlineSec) {
                int32_t idx = m_pendingReal30to60Idx;
                double realArrivalSec = m_pendingReal30to60ArrivalSec;
                m_pendingReal30to60Idx = -1;
                m_pendingReal30to60DeadlineSec = 0.0;
                m_pendingReal30to60ArrivalSec = 0.0;
                if (m_colorRing[idx]) {
                    PresentTexture(m_colorRing[idx].Get(), settings, false, false, false, realArrivalSec);
                }
            }
        } else {
            Sleep(15);
        }
    }

    if (timer) CloseHandle(timer);
    timeEndPeriod(1);
}

void D3D12Renderer::RecordCaptureTick(double nowSec, uint32_t w, uint32_t h, const std::wstring& fmtName) {
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    m_captureTimestamps.push_back(nowSec);
    double cutoff = nowSec - 1.0;
    while (!m_captureTimestamps.empty() && m_captureTimestamps.front() < cutoff) {
        m_captureTimestamps.erase(m_captureTimestamps.begin());
    }
    m_metricInputW = w;
    m_metricInputH = h;
    m_pixelFormatName = fmtName;
}

void D3D12Renderer::RecordDisplayTick(
    bool isInterpolated,
    bool isDuplicate,
    uint32_t outW,
    uint32_t outH)
{
    double now = NowSeconds();
    std::lock_guard<std::mutex> lk(m_metricsMutex);
    m_displayTimestamps.push_back(now);
    double cutoff = now - 1.0;
    while (!m_displayTimestamps.empty() && m_displayTimestamps.front() < cutoff) {
        m_displayTimestamps.erase(m_displayTimestamps.begin());
    }

    if (m_lastDisplayTickSec > 0.0) {
        double dtMs = (now - m_lastDisplayTickSec) * 1000.0;
        if (dtMs > 0.5 && dtMs < 200.0) {
            m_recentFrameTimesMs.push_back(dtMs);
            if (m_recentFrameTimesMs.size() > 60) {
                m_recentFrameTimesMs.erase(m_recentFrameTimesMs.begin());
            }
        }
    }
    m_lastDisplayTickSec = now;

    m_interpolatedActive = isInterpolated;
    m_duplicateDetected = isDuplicate;
    m_metricOutputW = outW;
    m_metricOutputH = outH;
}

SD_TelemetrySnapshot D3D12Renderer::GetTelemetrySnapshot() const {
    SD_TelemetrySnapshot snap{};
    double now = NowSeconds();
    double cutoff = now - 1.0;

    std::lock_guard<std::mutex> lk(m_metricsMutex);
    size_t capCount = 0;
    for (double t : m_captureTimestamps) if (t >= cutoff) ++capCount;
    size_t dispCount = 0;
    for (double t : m_displayTimestamps) if (t >= cutoff) ++dispCount;

    snap.captureFPS = static_cast<double>(capCount);
    snap.displayFPS = static_cast<double>(dispCount);
    snap.gpuTotalMs = m_gpuTotalMs;
    snap.interpMs = m_interpMs;
    snap.upscaleMs = m_upscaleMs;
    snap.captureToPresentMs = m_captureToPresentMs;
    snap.droppedFrames = m_droppedFrames;
    snap.inputWidth = static_cast<int32_t>(m_metricInputW);
    snap.inputHeight = static_cast<int32_t>(m_metricInputH);
    snap.outputWidth = static_cast<int32_t>(m_metricOutputW);
    snap.outputHeight = static_cast<int32_t>(m_metricOutputH);
    snap.duplicateDetected = m_duplicateDetected ? 1 : 0;
    snap.interpolatedFrameActive = m_interpolatedActive ? 1 : 0;
    snap.displayRefreshHz = m_displayRefreshHz;
    snap.isReceivingSignal = (m_isReceivingSignal && capCount > 0) ? 1 : 0;
    snap.isRifeReady = m_rife.IsReady() ? 1 : 0;
    snap.rifeIsFp16 = m_rife.IsFp16() ? 1 : 0;
    snap.usbLinkSpeed = static_cast<int32_t>(m_usbLinkSpeed);
    snap.usbIsBottlenecked = m_usbIsBottlenecked ? 1 : 0;
    snap.activeMediaTypeIndex = m_activeMediaTypeIndex;
    snap.forcedMediaTypeIndex = m_forcedMediaTypeIndex;
    snap.captureModesVersion = m_captureModesVersion;
    snap.reservedPad = 0;

    CopyWideString(snap.pixelFormatName, 64, m_pixelFormatName);
    CopyWideString(snap.gpuName, 128, m_gpuName);
    CopyWideString(snap.statusMessage, 256, m_statusMessage);
    CopyWideString(snap.rifeStatusMessage, 256, m_rife.GetStatusMessage());
    CopyWideString(snap.usbLinkLabel, 64, m_usbLinkLabel);

    int32_t count = static_cast<int32_t>(std::min<size_t>(60, m_recentFrameTimesMs.size()));
    snap.recentFrameCount = count;
    for (int32_t i = 0; i < count; ++i) {
        snap.recentFrameTimesMs[i] = m_recentFrameTimesMs[i];
    }
    return snap;
}

} // namespace sd
