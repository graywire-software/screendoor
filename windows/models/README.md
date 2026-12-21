# ScreenDoor RIFE Frame Interpolation Models

ScreenDoor for Windows uses **ONNX Runtime with the DirectML Execution Provider** (`ID3D12Resource` zero-copy GPU binding) to run lightweight **RIFE (Real-Time Intermediate Flow Estimation)** models across NVIDIA, AMD, and Intel GPUs.

## Default Model

- **Model:** `rife_v425_lite_fp16.onnx` (or `rife_v425_lite.onnx`)
- **Upstream:** [hzwer/Practical-RIFE](https://github.com/hzwer/Practical-RIFE) (MIT License)
- **ONNX Export:** [Gaurox/frameshift-models](https://huggingface.co/Gaurox/frameshift-models/tree/main/rife) (`rife_v425_lite.onnx`, Opset 17, DirectML-ready)
- **I/O Contract:**
  - `img0`: `float16` or `float32`, shape `[1, 3, H, W]`, RGB normalized `[0, 1]` (`H`, `W` multiples of 64)
  - `img1`: `float16` or `float32`, shape `[1, 3, H, W]`, RGB normalized `[0, 1]`
  - `middle`: `float16` or `float32`, shape `[1, 3, H, W]`, interpolated midpoint frame `[0, 1]`

## Setup

Run the helper script from `windows/tools/`:

```powershell
.\windows\tools\download_rife_model.ps1
```

This downloads `rife_v425_lite.onnx`, verifies its SHA-256 hash, and optionally creates an FP16-optimized `rife_v425_lite_fp16.onnx` for ~2x faster DirectML inference and half the VRAM bandwidth.

ScreenDoor searches for models automatically in this priority order:
1. `<AppDir>\models\rife_v425_lite_fp16.onnx`
2. `<AppDir>\models\rife_v425_lite.onnx`
3. `<RepoRoot>\windows\models\rife_v425_lite_fp16.onnx`
4. `<RepoRoot>\windows\models\rife_v425_lite.onnx`
