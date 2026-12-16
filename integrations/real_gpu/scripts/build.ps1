#Requires -Version 7.0
[CmdletBinding()]
param(
    [string]$CudaRoot = $(if ($env:CUDA_PATH) {$env:CUDA_PATH} elseif ($IsLinux) {'/usr/local/cuda'}),
    [string]$BuildRoot = (Join-Path $PSScriptRoot '../build'),
    [string]$Python = $(if ($IsLinux) {'python3'} else {'python'}),
    [string]$LlamaRepository,
    [switch]$WithAccessTrace,
    [switch]$PlatformV2,
    [switch]$PlatformTiles,
    [switch]$PlatformHost,
    [ValidateRange(1, 128)][int]$Jobs = 6
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$build = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildRoot)
if (-not $CudaRoot) { throw 'Set CUDA_PATH or pass -CudaRoot.' }
$cuda = (Resolve-Path -LiteralPath $CudaRoot).Path
$pythonExe = (Get-Command $Python -CommandType Application).Source | Select-Object -First 1
$llama = Join-Path $build 'dependencies/llama.cpp'
$prepare = @((Join-Path $PSScriptRoot 'prepare.py'), $llama)
if ($PlatformTiles) { $PlatformV2 = $true; $prepare += '--platform-tiles' }
if ($PlatformV2) { $prepare += '--platform-v2' }
if ($LlamaRepository) {
    if (Test-Path -LiteralPath $LlamaRepository) { $LlamaRepository = (Resolve-Path -LiteralPath $LlamaRepository).Path }
    $prepare += @('--repository', $LlamaRepository)
}
& $pythonExe @prepare
if ($LASTEXITCODE) { throw 'Could not prepare the pinned llama.cpp dependency.' }

if ($IsWindows) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    $vs = & $vswhere -latest -version '[17.0,18.0)' -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'Install Visual Studio 2022 with the x64 C++ and CMake tools.' }
    $env:VSLANG = '1033'
    & (Join-Path $vs 'Common7/Tools/Launch-VsDevShell.ps1') -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
    $cmake = Join-Path $vs 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'
    $ninja = Join-Path $vs 'Common7/IDE/CommonExtensions/Microsoft/CMake/Ninja/ninja.exe'
    $generator = @('-G','Ninja',"-DCMAKE_MAKE_PROGRAM=$ninja")
    $arch = '120a-real'
    $ext = '.exe'
} elseif ($IsLinux) {
    $cmake = (Get-Command cmake -CommandType Application | Select-Object -First 1).Source
    $generator = @('-G','Unix Makefiles')
    $arch = '89-real'
    $ext = ''
} else { throw 'GPU_RA requires Windows x64 or Linux x86_64.' }
$env:CUDA_PATH = $cuda
$env:PATH = (@((Join-Path $cuda 'bin'), (Join-Path $cuda 'bin/x64'), $env:PATH) -join [IO.Path]::PathSeparator)

$variants = @('result', 'native')
if ($PlatformV2) { $variants += 'ptx-native' }
if ($WithAccessTrace) { $variants += 'detail' }
foreach ($variant in $variants) {
    $dir = Join-Path $build $variant
    & $cmake -S $root -B $dir @generator '-DCMAKE_BUILD_TYPE=Release' `
        "-DLLAMA_SOURCE=$llama" "-DPython3_EXECUTABLE=$pythonExe" "-DCUDAToolkit_ROOT=$cuda" `
        "-DCMAKE_CUDA_COMPILER=$cuda/bin/nvcc$ext" "-DCMAKE_CUDA_ARCHITECTURES=$arch" "-DGPU_RA_VARIANT=$variant" `
        "-DGPU_RA_PLATFORM_V2=$([int][bool]$PlatformV2)" "-DGPU_RA_PLATFORM_TILES=$([int][bool]$PlatformTiles)" '-DCMAKE_EXPORT_COMPILE_COMMANDS=ON'
    if ($LASTEXITCODE) { throw "CMake configuration failed for $variant." }
    & $cmake --build $dir --target adapters --parallel $Jobs
    if ($LASTEXITCODE) { throw "Build failed for $variant." }
}
$registry = @{
    Destination = (Join-Path $build 'install')
    CudaRoot = $cuda
    Ptx = (Join-Path $build "result/bin/gpu-ra-ptx$ext")
    Matrix = (Join-Path $build "native/bin/gpu-ra-matrix$ext")
    Publish = (Join-Path $build "native/bin/gpu-ra-publish$ext")
}
if ($WithAccessTrace) { $registry.PtxDetail = Join-Path $build "detail/bin/gpu-ra-ptx$ext" }
if ($PlatformV2) { $registry.PtxNative = Join-Path $build "ptx-native/bin/gpu-ra-ptx$ext" }
if ($PlatformTiles) {
    $registry.ScopedNative = Join-Path $build "ptx-native/bin/gpu-ra-scoped-model$ext"
    $registry.ScopedTarget = Join-Path $build "result/bin/gpu-ra-scoped-model$ext"
}
if ($PlatformHost) {
    $hostDir=Join-Path $build 'host'
    $headerDir=@((Join-Path $cuda 'include'),(Join-Path $cuda 'extras/CUPTI/include')) |
        Where-Object {Test-Path -LiteralPath (Join-Path $_ 'cupti.h')} | Select-Object -First 1
    if (!$headerDir) {throw 'CUPTI headers unavailable for host collector'}
    & $cmake -S (Join-Path $root 'host') -B $hostDir @generator '-DCMAKE_BUILD_TYPE=Release' "-DLLAMA_VENDOR=$llama/vendor" "-DGPU_RA_TOOLKIT_HEADERS=$headerDir"
    if($LASTEXITCODE){throw 'Host-only CMake configuration failed'}
    & $cmake --build $hostDir --parallel $Jobs
    if($LASTEXITCODE){throw 'Host-only build failed'}
    $registry.HostCli=Join-Path $hostDir "bin/gpu-ra-host-cli$ext"
}
& (Join-Path $PSScriptRoot 'configure.ps1') @registry
