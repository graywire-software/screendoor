#include "RifeInterpolator.h"

namespace sd {

RifeInterpolator::~RifeInterpolator() {
    Shutdown();
}

bool RifeInterpolator::Initialize(
    ID3D12Device* d3dDevice,
    IDMLDevice* dmlDevice,
    ID3D12CommandQueue* cmdQueue,
    const std::wstring& modelPath)
{
    Shutdown();

    m_d3dDevice = d3dDevice;
    m_dmlDevice = dmlDevice;
    m_cmdQueue = cmdQueue;
    m_modelPath = modelPath;

    if (!d3dDevice || !dmlDevice || !cmdQueue) {
        m_statusMessage = L"DirectML device not initialized";
        return false;
    }

    if (modelPath.empty() || !std::filesystem::exists(modelPath)) {
        m_statusMessage = L"RIFE ONNX model missing (run windows\\tools\\download_rife_model.ps1)";
        return false;
    }

    try {
        m_env = std::make_unique<Ort::Env>(ORT_LOGGING_LEVEL_ERROR, "ScreenDoorRIFE");

        const OrtApi& api = Ort::GetApi();
        OrtStatus* st = api.GetExecutionProviderApi(
            "DML",
            ORT_API_VERSION,
            reinterpret_cast<const void**>(&m_ortDmlApi));
        if (st != nullptr || m_ortDmlApi == nullptr) {
            if (st) api.ReleaseStatus(st);
            m_statusMessage = L"ONNX Runtime DirectML API unavailable";
            return false;
        }

        m_dmlMemInfo = std::make_unique<Ort::MemoryInfo>(
            "DML", OrtDeviceAllocator, 0, OrtMemTypeDefault);

        // Build initial static-shape DirectML session at 720p Fast (1280x768) to validate model & inspect I/O
        if (!BuildSessionForDimensions(1280, 768)) {
            Shutdown();
            return false;
        }

        m_ready = true;
        std::filesystem::path p(modelPath);
        m_statusMessage = L"DirectML Ready (" + p.filename().wstring() +
            (m_isFp16 ? L" · FP16)" : L" · FP32)");
        return true;
    } catch (const std::exception& ex) {
        std::string msg = ex.what();
        m_statusMessage = L"RIFE load failed: " + std::wstring(msg.begin(), msg.end());
        Shutdown();
        return false;
    }
}

bool RifeInterpolator::BuildSessionForDimensions(uint32_t tensorWidth, uint32_t tensorHeight) {
    if (!m_env || !m_ortDmlApi || !m_dmlDevice || !m_cmdQueue) return false;

    try {
        m_ioBinding.reset();
        m_session.reset();

        const OrtApi& api = Ort::GetApi();
        Ort::SessionOptions opts;
        opts.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        opts.DisableMemPattern();
        opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        // Pin dynamic 'height' and 'width' dimensions so DirectML compiles a fused static
        // DML_GRAPH with Tensor Core / WMMA / XMX metacommands across NVIDIA, AMD, and Intel GPUs!
        if (OrtStatus* s1 = api.AddFreeDimensionOverrideByName(opts, "height", static_cast<int64_t>(tensorHeight))) {
            api.ReleaseStatus(s1);
        }
        if (OrtStatus* s2 = api.AddFreeDimensionOverrideByName(opts, "width", static_cast<int64_t>(tensorWidth))) {
            api.ReleaseStatus(s2);
        }

        OrtStatus* st = m_ortDmlApi->SessionOptionsAppendExecutionProvider_DML1(
            opts, m_dmlDevice, m_cmdQueue);
        if (st != nullptr) {
            std::string err = api.GetErrorMessage(st);
            api.ReleaseStatus(st);
            m_statusMessage = L"DirectML EP init failed: " + std::wstring(err.begin(), err.end());
            return false;
        }

        m_session = std::make_unique<Ort::Session>(*m_env, m_modelPath.c_str(), opts);

        Ort::AllocatorWithDefaultOptions alloc;
        if (m_session->GetInputCount() < 2 || m_session->GetOutputCount() < 1) {
            m_statusMessage = L"Unexpected RIFE ONNX signature (expected >=2 inputs, >=1 output)";
            return false;
        }

        {
            auto n0 = m_session->GetInputNameAllocated(0, alloc);
            auto n1 = m_session->GetInputNameAllocated(1, alloc);
            auto o0 = m_session->GetOutputNameAllocated(0, alloc);
            m_input0Name = n0.get();
            m_input1Name = n1.get();
            m_outputName = o0.get();
        }

        auto typeInfo = m_session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
        auto elemType = typeInfo.GetElementType();
        if (elemType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16) {
            m_isFp16 = true;
        } else if (elemType == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
            m_isFp16 = false;
        } else {
            m_statusMessage = L"Unsupported RIFE tensor element type (expected FP16 or FP32)";
            return false;
        }

        return true;
    } catch (const std::exception& ex) {
        std::string msg = ex.what();
        m_statusMessage = L"RIFE session build failed: " + std::wstring(msg.begin(), msg.end());
        return false;
    }
}

void RifeInterpolator::Shutdown() {
    m_ready = false;
    ReleaseTensorBuffers();
    m_ioBinding.reset();
    m_session.reset();
    m_dmlMemInfo.reset();
    m_env.reset();
    m_ortDmlApi = nullptr;
}

void RifeInterpolator::ReleaseTensorBuffers() {
    m_ioBinding.reset();

    if (m_ortDmlApi) {
        if (m_img0DmlAlloc) {
            m_ortDmlApi->FreeGPUAllocation(m_img0DmlAlloc);
            m_img0DmlAlloc = nullptr;
        }
        if (m_img1DmlAlloc) {
            m_ortDmlApi->FreeGPUAllocation(m_img1DmlAlloc);
            m_img1DmlAlloc = nullptr;
        }
        if (m_outDmlAlloc) {
            m_ortDmlApi->FreeGPUAllocation(m_outDmlAlloc);
            m_outDmlAlloc = nullptr;
        }
    }

    m_img0Buffer.Reset();
    m_img1Buffer.Reset();
    m_outBuffer.Reset();
    m_tensorWidth = 0;
    m_tensorHeight = 0;
    m_tensorBytes = 0;
}

bool RifeInterpolator::EnsureBuffers(uint32_t tensorWidth, uint32_t tensorHeight) {
    if (!m_ready || !m_d3dDevice || !m_ortDmlApi) {
        return false;
    }

    tensorWidth = AlignUp(std::max(64u, tensorWidth), 64u);
    tensorHeight = AlignUp(std::max(64u, tensorHeight), 64u);

    if (m_img0Buffer && m_session && m_ioBinding &&
        m_tensorWidth == tensorWidth && m_tensorHeight == tensorHeight) {
        return true;
    }

    ReleaseTensorBuffers();

    // Rebuild static-dimension DirectML session for the new tensor shape
    if (!BuildSessionForDimensions(tensorWidth, tensorHeight)) {
        return false;
    }

    const uint64_t elemSize = m_isFp16 ? 2ull : 4ull;
    const uint64_t rawBytes = 1ull * 3ull * tensorHeight * tensorWidth * elemSize;
    const uint64_t alignedBytes = AlignUp64(rawBytes, 256ull);

    D3D12_HEAP_PROPERTIES heapProps{};
    heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = alignedBytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    auto createBuf = [&](ComPtr<ID3D12Resource>& outRes, void*& outDmlAlloc) -> bool {
        HRESULT hr = m_d3dDevice->CreateCommittedResource(
            &heapProps,
            D3D12_HEAP_FLAG_NONE,
            &desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(&outRes));
        if (FAILED(hr)) return false;

        OrtStatus* st = m_ortDmlApi->CreateGPUAllocationFromD3DResource(outRes.Get(), &outDmlAlloc);
        if (st != nullptr) {
            Ort::GetApi().ReleaseStatus(st);
            return false;
        }
        return true;
    };

    if (!createBuf(m_img0Buffer, m_img0DmlAlloc) ||
        !createBuf(m_img1Buffer, m_img1DmlAlloc) ||
        !createBuf(m_outBuffer, m_outDmlAlloc)) {
        ReleaseTensorBuffers();
        m_statusMessage = L"Failed to allocate DirectML zero-copy D3D12 buffers";
        return false;
    }

    try {
        std::array<int64_t, 4> shape = {
            1, 3, static_cast<int64_t>(tensorHeight), static_cast<int64_t>(tensorWidth)
        };
        const auto ortType = m_isFp16
            ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
            : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;

        Ort::Value val0 = Ort::Value::CreateTensor(
            *m_dmlMemInfo, m_img0DmlAlloc, static_cast<size_t>(rawBytes),
            shape.data(), shape.size(), ortType);
        Ort::Value val1 = Ort::Value::CreateTensor(
            *m_dmlMemInfo, m_img1DmlAlloc, static_cast<size_t>(rawBytes),
            shape.data(), shape.size(), ortType);
        Ort::Value valOut = Ort::Value::CreateTensor(
            *m_dmlMemInfo, m_outDmlAlloc, static_cast<size_t>(rawBytes),
            shape.data(), shape.size(), ortType);

        m_ioBinding = std::make_unique<Ort::IoBinding>(*m_session);
        m_ioBinding->BindInput(m_input0Name.c_str(), val0);
        m_ioBinding->BindInput(m_input1Name.c_str(), val1);
        m_ioBinding->BindOutput(m_outputName.c_str(), valOut);

        m_tensorWidth = tensorWidth;
        m_tensorHeight = tensorHeight;
        m_tensorBytes = rawBytes;
        return true;
    } catch (const std::exception& ex) {
        std::string msg = ex.what();
        m_statusMessage = L"DirectML IoBinding failed: " + std::wstring(msg.begin(), msg.end());
        ReleaseTensorBuffers();
        return false;
    }
}

bool RifeInterpolator::Run(double* outInferenceMs) {
    if (!m_ready || !m_session || !m_ioBinding) return false;
    try {
        double t0 = NowSeconds();
        Ort::RunOptions runOpts;
        m_session->Run(runOpts, *m_ioBinding);
        if (outInferenceMs) {
            *outInferenceMs = (NowSeconds() - t0) * 1000.0;
        }
        return true;
    } catch (const std::exception& ex) {
        std::string msg = ex.what();
        m_statusMessage = L"RIFE inference error: " + std::wstring(msg.begin(), msg.end());
        return false;
    }
}

} // namespace sd
