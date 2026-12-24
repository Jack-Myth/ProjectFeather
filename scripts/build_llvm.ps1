param(
    [Parameter(Position = 0)]
    [string]$SourcePath,
    [ValidateSet('x64', 'arm64', 'x86')]
    [string]$Arch = 'x64',
    [ValidateSet('Release', 'RelWithDebInfo', 'Debug')]
    [string]$Configuration = 'Release',
    [ValidateSet('md', 'mt')]
    [string]$Runtime = 'md',
    [string]$BuildDirectory,
    [string]$InstallPrefix,
    [ValidateRange(0, 1024)]
    [int]$Jobs = 0,
    [switch]$Clean,
    [switch]$Help
)

$ErrorActionPreference = 'Stop'
if ($args.Count) { throw "Unexpected argument(s): $args. Use -Help to list the supported options." }

if ($Help -or [string]::IsNullOrWhiteSpace($SourcePath)) {
    @"
build_llvm.ps1 <SourcePath> [-Arch x64|arm64|x86] [-Configuration Release|RelWithDebInfo|Debug]
               [-Runtime md|mt] [-BuildDirectory PATH] [-InstallPrefix PATH]
               [-Jobs N] [-Clean] [-Help]

  Builds a minimal static LLVM + lld SDK for ProjectFeather AOT with no external
  compression/XML dependencies (zlib, zstd, libxml2, curl, httplib all disabled).

  SourcePath       Path to the LLVM source root (llvm-project) or its llvm/ subdirectory.
                   Defaults are resolved relative to the parent directory of SourcePath.
  -Arch            Target architecture: x64 (default), arm64, or x86.
                   x64/x86 builds the X86 target; arm64 builds the AArch64 target.
  -Configuration   CMake build type: Release (default), RelWithDebInfo, or Debug.
  -Runtime         MSVC runtime library: md (default, /MD) or mt (/MT).
                   For Debug builds, 'd' is appended automatically (/MDd or /MTd).
  -BuildDirectory  CMake/Ninja build directory.
                   Defaults to <Parent>\llvm-build-<arch>-<config>.
  -InstallPrefix   Installation directory for the resulting LLVM SDK.
                   Defaults to <Parent>\llvm-install-<arch>-<config>.
  -Jobs N          Parallel compile jobs (0 uses Ninja default).
  -Clean           Remove the existing build directory before configuring.
  -Help            Show this help message.

Example:
  .\scripts\build_llvm.ps1 C:\Users\JackMyth\Documents\Projects\llvm-project
  .\scripts\build_llvm.ps1 C:\Users\JackMyth\Documents\Projects\llvm-project -Arch x64 -Runtime md
"@
    if (-not $Help -and [string]::IsNullOrWhiteSpace($SourcePath)) { exit 1 }
    return
}

function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program $($Arguments -join ' ') failed with exit code $LASTEXITCODE." }
}

$ResolvedSource = (Resolve-Path -LiteralPath $SourcePath).Path
if (Test-Path -LiteralPath (Join-Path $ResolvedSource 'llvm\CMakeLists.txt')) {
    $LlvmRoot = $ResolvedSource
    $LlvmSourceDir = Join-Path $ResolvedSource 'llvm'
} elseif (Test-Path -LiteralPath (Join-Path $ResolvedSource 'CMakeLists.txt')) {
    $LlvmSourceDir = $ResolvedSource
    $LlvmRoot = Split-Path -Parent $ResolvedSource
} else {
    throw "Could not find llvm\CMakeLists.txt or CMakeLists.txt under '$ResolvedSource'."
}

$ParentDir = Split-Path -Parent $LlvmRoot
$ConfigTag = $Configuration.ToLowerInvariant()
if ([string]::IsNullOrWhiteSpace($BuildDirectory)) {
    $BuildDirectory = Join-Path $ParentDir "llvm-build-$Arch-$ConfigTag"
}
if ([string]::IsNullOrWhiteSpace($InstallPrefix)) {
    $InstallPrefix = Join-Path $ParentDir "llvm-install-$Arch-$ConfigTag"
}

$Build = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildDirectory)
$Prefix = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($InstallPrefix)

$VsArchMap = @{
    x64 = 'amd64'
    arm64 = 'arm64'
    x86 = 'x86'
}
$LlvmTargetMap = @{
    x64 = 'X86'
    arm64 = 'AArch64'
    x86 = 'X86'
}
$VsArch = $VsArchMap[$Arch]
$LlvmTarget = $LlvmTargetMap[$Arch]

if ($Configuration -eq 'Debug') {
    $MsvcRuntime = if ($Runtime -eq 'md') { 'MultiThreadedDebugDLL' } else { 'MultiThreadedDebug' }
} else {
    $MsvcRuntime = if ($Runtime -eq 'md') { 'MultiThreadedDLL' } else { 'MultiThreaded' }
}

if ($env:VSCMD_ARG_TGT_ARCH -ne $Arch -or $env:VSCMD_ARG_HOST_ARCH -ne 'x64') {
    $VsWhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $Installation = & $VsWhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $Installation) { throw 'Visual Studio with MSVC x64 tools is required.' }
    & (Join-Path $Installation 'Common7\Tools\Launch-VsDevShell.ps1') -Arch $VsArch -HostArch amd64 -SkipAutomaticLocation
}

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw 'cmake is required on PATH.'
}
if (-not (Get-Command ninja -ErrorAction SilentlyContinue)) {
    throw 'ninja is required on PATH.'
}

if ($Clean -and (Test-Path -LiteralPath $Build)) {
    Write-Host "Cleaning build directory: $Build"
    Remove-Item -LiteralPath $Build -Recurse -Force
}

$HasLld = Test-Path -LiteralPath (Join-Path $LlvmRoot 'lld\CMakeLists.txt')
$CMakeArgs = @(
    '-G', 'Ninja',
    '-S', $LlvmSourceDir,
    '-B', $Build,
    "-DCMAKE_BUILD_TYPE=$Configuration",
    "-DCMAKE_INSTALL_PREFIX=$Prefix",
    '-DCMAKE_POLICY_DEFAULT_CMP0091=NEW',
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=$MsvcRuntime",
    "-DLLVM_TARGETS_TO_BUILD=$LlvmTarget",
    '-DBUILD_SHARED_LIBS=OFF',
    '-DLLVM_BUILD_LLVM_DYLIB=OFF',
    '-DLLVM_ENABLE_RTTI=OFF',
    '-DLLVM_ENABLE_EH=OFF',
    '-DLLVM_ENABLE_ASSERTIONS=OFF',
    '-DLLVM_ENABLE_ZLIB=OFF',
    '-DLLVM_ENABLE_ZSTD=OFF',
    '-DLLVM_ENABLE_LIBXML2=OFF',
    '-DLLVM_ENABLE_CURL=OFF',
    '-DLLVM_ENABLE_HTTPLIB=OFF',
    '-DLLVM_ENABLE_LIBEDIT=OFF',
    '-DLLVM_ENABLE_TERMINFO=OFF',
    '-DLLVM_ENABLE_FFI=OFF',
    '-DLLVM_ENABLE_PLUGINS=OFF',
    '-DLLVM_ENABLE_BINDINGS=OFF',
    '-DLLVM_ENABLE_OCAMLDOC=OFF',
    '-DLLVM_INCLUDE_TESTS=OFF',
    '-DLLVM_BUILD_TESTS=OFF',
    '-DLLVM_INCLUDE_EXAMPLES=OFF',
    '-DLLVM_BUILD_EXAMPLES=OFF',
    '-DLLVM_INCLUDE_BENCHMARKS=OFF',
    '-DLLVM_BUILD_BENCHMARKS=OFF',
    '-DLLVM_INCLUDE_DOCS=OFF',
    '-DLLVM_BUILD_DOCS=OFF',
    '-DLLVM_BUILD_UTILS=OFF',
    '-DLLVM_INCLUDE_UTILS=OFF',
    '-DLLVM_BUILD_TOOLS=ON',
    '-DLLVM_OPTIMIZED_TABLEGEN=ON'
)
if ($HasLld) {
    $CMakeArgs += '-DLLVM_ENABLE_PROJECTS=lld'
} else {
    Write-Warning "lld directory not found under '$LlvmRoot'; building LLVM without lld-link."
}

Write-Host "Configuring LLVM ($Arch, $Configuration, $MsvcRuntime, target=$LlvmTarget)"
Write-Host "  Source : $LlvmSourceDir"
Write-Host "  Build  : $Build"
Write-Host "  Install: $Prefix"
Invoke-Checked cmake $CMakeArgs

$BuildArgs = @('--build', $Build, '--target', 'install')
if ($Jobs -gt 0) {
    $BuildArgs += @('--parallel', $Jobs.ToString())
}
Write-Host 'Building and installing LLVM...'
Invoke-Checked cmake $BuildArgs

$PrefixForward = $Prefix.Replace('\', '/')
Write-Host "LLVM SDK is ready at $Prefix"
Write-Host "You can build ProjectFeather with:"
Write-Host "  .\scripts\build.ps1 -D 'llvm_prefix=$PrefixForward'"
