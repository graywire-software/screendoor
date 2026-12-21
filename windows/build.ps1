param(
    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",
    [switch]$SkipModelDownload,
    [switch]$SelfTest
)

$ErrorActionPreference = "Stop"

$winRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$buildRoot = Join-Path $env:LOCALAPPDATA "ScreenDoorBuild"
$engineSrc = Join-Path $winRoot "ScreenDoor.Engine"
$engineBuild = Join-Path $buildRoot "engine"
$appProj = Join-Path $winRoot "ScreenDoor.App\ScreenDoor.App.csproj"
$appObj = Join-Path $buildRoot "app\obj\"
$appOut = Join-Path $buildRoot "app\bin\$Configuration\"

# 1. Ensure RIFE ONNX model exists
$modelsDir = Join-Path $winRoot "models"
if (-not $SkipModelDownload -and -not (Test-Path (Join-Path $modelsDir "rife_v425_lite_fp16.onnx")) -and -not (Test-Path (Join-Path $modelsDir "rife_v425_lite.onnx"))) {
    & (Join-Path $winRoot "tools\download_rife_model.ps1")
}

# 2. Restore ONNX Runtime DirectML + DirectML NuGet packages into local NuGet cache
Write-Host "==> Restoring ONNX Runtime DirectML & DirectML native packages..."
dotnet restore (Join-Path $engineSrc "NativeDeps.csproj") `
    -p:BaseIntermediateOutputPath="$buildRoot\NativeDeps\obj\" `
    -p:BaseOutputPath="$buildRoot\NativeDeps\bin\"

# 3. Locate Visual Studio CMake and compile ScreenDoor.Engine.dll
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -property installationPath
$cmake = Join-Path $vsPath "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if (-not (Test-Path $cmake)) {
    $cmake = (Get-Command cmake -ErrorAction Stop).Source
}

Write-Host "==> Building ScreenDoor.Engine ($Configuration, x64)..."
& $cmake -S $engineSrc -B $engineBuild -G "Visual Studio 17 2022" -A x64
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& $cmake --build $engineBuild --config $Configuration --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 4. Build WinUI 3 Fluent App
$nativeBinDir = Join-Path $engineBuild $Configuration
Write-Host "==> Building ScreenDoor WinUI 3 App ($Configuration, win-x64)..."
dotnet build $appProj `
    -c $Configuration `
    -p:Platform=x64 `
    -p:NativeBuildDir="$nativeBinDir" `
    -p:BaseIntermediateOutputPath="$appObj" `
    -p:OutputPath="$appOut"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

# 5. Stage portable Release bundle into repo dist/ScreenDoor-Windows/
$repoRoot = Split-Path -Parent $winRoot
$distDir = Join-Path $repoRoot "dist\ScreenDoor-Windows"
if ($Configuration -eq "Release") {
    New-Item -ItemType Directory -Force -Path $distDir | Out-Null
    robocopy $appOut $distDir /MIR /XF *.pdb rife_v425_lite.onnx /NFL /NDL /NJH /NJS | Out-Null
    if ($LASTEXITCODE -gt 7) { exit $LASTEXITCODE }
    $LASTEXITCODE = 0
}

Write-Host ""
Write-Host "Build succeeded!" -ForegroundColor Green
Write-Host "WinUI 3 App:  $(if ($Configuration -eq 'Release') { Join-Path $distDir 'ScreenDoor.exe' } else { Join-Path $appOut 'ScreenDoor.exe' })"
Write-Host "Self-Test:    $(Join-Path $nativeBinDir 'ScreenDoor.SelfTest.exe')"

if ($SelfTest) {
    Write-Host ""
    Write-Host "==> Running DirectX 12 + FSR 1.0 + ONNX DirectML RIFE Self-Test..."
    $modelFile = Join-Path $modelsDir "rife_v425_lite_fp16.onnx"
    if (-not (Test-Path $modelFile)) { $modelFile = Join-Path $modelsDir "rife_v425_lite.onnx" }
    if (Test-Path $modelFile) {
        & (Join-Path $nativeBinDir "ScreenDoor.SelfTest.exe") --model $modelFile
    } else {
        & (Join-Path $nativeBinDir "ScreenDoor.SelfTest.exe")
    }
}
