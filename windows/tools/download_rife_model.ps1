param(
    [switch]$SkipFp16
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$modelsDir = Join-Path (Split-Path -Parent $scriptDir) "models"
New-Item -ItemType Directory -Force -Path $modelsDir | Out-Null

$url = "https://huggingface.co/Gaurox/frameshift-models/resolve/main/rife/rife_v425_lite.onnx"
$expectedSha256 = "FD9AD9E7AD52790E526423BD6BE0D93F6D7929441869BC6B448E828A2D820BB8"
$fp32Path = Join-Path $modelsDir "rife_v425_lite.onnx"
$fp16Path = Join-Path $modelsDir "rife_v425_lite_fp16.onnx"

if (-not (Test-Path $fp32Path)) {
    Write-Host "Downloading rife_v425_lite.onnx (~21.6 MB)..."
    Invoke-WebRequest -Uri $url -OutFile $fp32Path
}

$actualHash = (Get-FileHash -Path $fp32Path -Algorithm SHA256).Hash.ToUpperInvariant()
if ($actualHash -ne $expectedSha256) {
    Write-Error "SHA256 mismatch! Expected $expectedSha256, got $actualHash"
}
Write-Host "Verified rife_v425_lite.onnx (SHA256 OK)."

if (-not $SkipFp16 -and (Get-Command python -ErrorAction SilentlyContinue)) {
    Write-Host "Converting to FP16 for faster DirectML inference..."
    python (Join-Path $scriptDir "convert_rife_fp16.py") $fp32Path $fp16Path
}
