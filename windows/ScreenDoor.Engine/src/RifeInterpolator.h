#pragma once

#include "Common.h"
#include <onnxruntime_cxx_api.h>
#include <dml_provider_factory.h>

namespace sd {

/// Zero-copy ONNX Runtime + DirectML RIFE frame interpolator.
/// Shares the renderer's ID3D12Device, IDMLDevice, and ID3D12CommandQueue so input/output
/// ID3D12Resource GPU buffers are bound directly via OrtDmlApi::CreateGPUAllocationFromD3DResource
/// with zero CPU readback across NVIDIA, AMD, and Intel GPUs.
class RifeInterpolator {
public:
    RifeInterpolator() = default;
    ~RifeInterpolator();

    RifeInterpolator(const RifeInterpolator&) = delete;
    RifeInterpolator& operator=(const RifeInterpolator&) = delete;

    bool Initialize(
        ID3D12Device* d3dDevice,
        IDMLDevice* dmlDevice,
        ID3D12CommandQueue* cmdQueue,
        const std::wstring& modelPath);

    void Shutdown();

    bool IsReady() const { return m_ready; }
    bool IsFp16() const { return m_isFp16; }
    const std::wstring& GetStatusMessage() const { return m_statusMessage; }
    const std::wstring& GetModelPath() const { return m_modelPath; }

    /// Ensures GPU tensor buffers exist for the given tensor dimensions (must be multiples of 64).
    bool EnsureBuffers(uint32_t tensorWidth, uint32_t tensorHeight);

    ID3D12Resource* GetInput0Buffer() const { return m_img0Buffer.Get(); }
    ID3D12Resource* GetInput1Buffer() const { return m_img1Buffer.Get(); }
    ID3D12Resource* GetOutputBuffer() const { return m_outBuffer.Get(); }
    uint32_t GetTensorWidth() const { return m_tensorWidth; }
    uint32_t GetTensorHeight() const { return m_tensorHeight; }
    uint64_t GetTensorByteSize() const { return m_tensorBytes; }

    /// Executes RIFE inference on the shared DirectML command queue using pre-bound GPU buffers.
    /// Caller must ensure img0Buffer & img1Buffer are populated and transitioned to UNORDERED_ACCESS/COMMON.
    bool Run(double* outInferenceMs = nullptr);

private:
    bool BuildSessionForDimensions(uint32_t tensorWidth, uint32_t tensorHeight);
    void ReleaseTensorBuffers();

    ID3D12Device* m_d3dDevice = nullptr;
    IDMLDevice* m_dmlDevice = nullptr;
    ID3D12CommandQueue* m_cmdQueue = nullptr;

    const OrtDmlApi* m_ortDmlApi = nullptr;
    std::unique_ptr<Ort::Env> m_env;
    std::unique_ptr<Ort::Session> m_session;
    std::unique_ptr<Ort::IoBinding> m_ioBinding;
    std::unique_ptr<Ort::MemoryInfo> m_dmlMemInfo;

    std::string m_input0Name = "img0";
    std::string m_input1Name = "img1";
    std::string m_outputName = "middle";
    bool m_isFp16 = false;
    bool m_ready = false;

    uint32_t m_tensorWidth = 0;
    uint32_t m_tensorHeight = 0;
    uint64_t m_tensorBytes = 0;

    ComPtr<ID3D12Resource> m_img0Buffer;
    ComPtr<ID3D12Resource> m_img1Buffer;
    ComPtr<ID3D12Resource> m_outBuffer;

    void* m_img0DmlAlloc = nullptr;
    void* m_img1DmlAlloc = nullptr;
    void* m_outDmlAlloc = nullptr;

    std::wstring m_modelPath;
    std::wstring m_statusMessage = L"RIFE model not loaded";
};

} // namespace sd
