param(
    [Alias('DebugBuild')][switch]$Debug,
    [Alias('WithoutPgo')][switch]$NoPgo,
    [string]$BuildDirectory,
    [switch]$WithoutDebugger,
    [switch]$WithoutFfi,
    [ValidateRange(0, 1024)]
    [int]$Jobs = 0,
    [switch]$SkipTests,
    [switch]$ProjectOnly,
    [Alias('D')][string[]]$MesonOption,
    [switch]$Help
)

$ErrorActionPreference = 'Stop'
if ($args.Count) { throw "Unexpected build argument(s): $args. Use -Help to list the supported options." }
if ($Help) {
    @"
build.ps1 [-Debug] [-NoPgo] [-BuildDirectory PATH] [-Jobs N] [-WithoutDebugger]
          [-WithoutFfi] [-ProjectOnly] [-SkipTests] [-MesonOption KEY=VALUE,...] [-Help]

  Default          Full Windows x64 Release build with PGO, LTO, all modules,
                   JIT, AOT and tests. Requires MSVC and the LLVM 21 SDK.
  -Debug           Debug build with symbols, assertions, no optimization, LTO or PGO.
  -NoPgo           Skip profile training. Release retains optimization and LTO.
  -BuildDirectory  Defaults to build/release or build/debug in the repository root.
                   Re-running the script reconfigures the same directory.
  -Jobs N          Parallel compile and test jobs, 0 (default) uses tool defaults.
  -WithoutDebugger Disable debugger support and the TCP debugger executable.
  -WithoutFfi      Disable foreign calls and FFI utilities.
  -SkipTests       Build test targets but skip execution.
  -ProjectOnly     Omit project tests and fixtures from the build graph and skip execution.
                   PGO still builds and runs runtime-bench for profile training.
  -MesonOption     PowerShell string array of Meson options (alias -D).
                   Use key=value or -Dkey=value. One value per array element.
                   Options override defaults for this invocation.
  -Help            Show help before initializing any tools.

  build_cli=true   Build the CLI distribution alongside libfeather.
  compiler=true    Build the source compiler and its tools.
  debugger=true    Build the debugger CLI and bundle debugger support.
  network=true     Build the TCP/UDP module.
  audio=true       Build SDL3 WAV and Ogg Opus playback.
  build_tests=true Build the project's tests and fixtures.
  jit=enabled      Build the AsmJit x86-64 JIT.
  aot=enabled      Build the .fnc loader and LLVM backend in featherc.
  render2d=enabled Build the SDL3/bgfx renderer.
  ffi=auto         Enable foreign calls on Windows x64.
  type_contracts=auto  Check VM call contracts in Debug.
                   Feature values: enabled, disabled, auto. Booleans: true, false.
  llvm_prefix      LLVM 21 SDK root. Set on first setup or put llvm-config on PATH.
  buildtype        release or debug. Debug also selects the build/debug directory.
  optimization     Release: 3, Debug: 0. b_lto and b_ndebug default to true for
                   Release and false for Debug. PGO requires b_lto=true.
  b_vscrt          md for compatibility with a Release LLVM SDK; can be overridden.
  msvc_pgo         Managed by the script (generate/use or off).

  .\scripts\build.ps1 -D 'llvm_prefix=C:/SDK/LLVM 21'
  .\scripts\build.ps1 -NoPgo -ProjectOnly
  .\scripts\build.ps1 -Debug -D 'aot=disabled','render2d=disabled'
"@
    return
}

$Overrides = @{}
foreach ($Option in $MesonOption) {
    if ($Option -notmatch '^(?:-D)?([\w.:-]+)=(.*)$') { throw "Expected a Meson key=value, got '$Option'." }
    $Overrides[$Matches[1]] = $Matches[2]
}
if ($Overrides.ContainsKey('msvc_pgo')) { throw 'Use -NoPgo to disable the managed PGO stages.' }
$Configuration = if ($Debug) { 'debug' } else { 'release' }
if ($Overrides.ContainsKey('buildtype')) {
    $Configuration = $Overrides['buildtype']
    if ($Configuration -notin 'release','debug' -or ($Debug -and $Configuration -ne 'debug')) {
        throw 'Use buildtype=release or buildtype=debug consistently with -Debug.'
    }
}
$Release = $Configuration -eq 'release'
$UsePgo = $Release -and -not $NoPgo
$Settings = [ordered]@{
    buildtype = $Configuration
    optimization = if ($Release) { '3' } else { '0' }
    b_lto = $Release.ToString().ToLowerInvariant()
    b_ndebug = $Release.ToString().ToLowerInvariant()
    b_vscrt = 'md'
    build_cli = 'true'
    compiler = 'true'
    debugger = (-not $WithoutDebugger).ToString().ToLowerInvariant()
    ffi = if ($WithoutFfi) { 'disabled' } else { 'auto' }
    jit = 'enabled'
    aot = 'enabled'
    render2d = 'enabled'
    network = 'true'
    audio = 'true'
    type_contracts = 'auto'
    build_tests = (-not $ProjectOnly).ToString().ToLowerInvariant()
}
foreach ($Key in $Overrides.Keys) { $Settings[$Key] = $Overrides[$Key] }
if ($Settings.compiler -eq 'false' -or $Settings.build_cli -eq 'false') { $UsePgo = $false } # The training workloads require source compilation.
if ($ProjectOnly -and $Settings.build_tests -ne 'false') { throw '-ProjectOnly requires build_tests=false.' }
if ($UsePgo -and $Settings.b_lto -ne 'true') { throw 'PGO requires b_lto=true. Use -NoPgo to disable it.' }
$SourceDirectory = (Get-Item -LiteralPath $PSScriptRoot).Parent.FullName
if ([string]::IsNullOrWhiteSpace($BuildDirectory)) { $BuildDirectory = Join-Path $SourceDirectory "build/$Configuration" }
$Build = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildDirectory)

function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program $Arguments failed with exit code $LASTEXITCODE." }
}

if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64' -or $env:VSCMD_ARG_HOST_ARCH -ne 'x64') {
    $VsWhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    $Installation = & $VsWhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $Installation) { throw 'Visual Studio with MSVC x64 tools is required.' }
    & (Join-Path $Installation 'Common7\Tools\Launch-VsDevShell.ps1') -Arch amd64 -HostArch amd64 -SkipAutomaticLocation
}
$SetupArguments = @('setup', $Build, $SourceDirectory)
foreach ($Key in $Settings.Keys) { $SetupArguments += "-D$Key=$($Settings[$Key])" }
$CompileArguments = @('compile', '-C', $Build)
if ($Jobs -gt 0) { $CompileArguments += @('--jobs', $Jobs.ToString()) }
if (Test-Path -LiteralPath (Join-Path $Build 'meson-private\coredata.dat')) {
    $SetupArguments += '--reconfigure'
    # Older build/release caches validate -D arguments before discovering new project options.
    $CachedOptions = Get-Content -LiteralPath (Join-Path $Build 'meson-info/intro-buildoptions.json') -Raw | ConvertFrom-Json
    if ($CachedOptions.name -notcontains 'build_tests') {
        Invoke-Checked meson @('setup', '--reconfigure', $Build, $SourceDirectory)
    }
}
$Stage = if ($UsePgo) { 'generate' } else { 'off' }
Invoke-Checked meson ($SetupArguments + "-Dmsvc_pgo=$Stage")

function Build-WithPgo {
    $ToolDirectory = Split-Path (Get-Command cl.exe -CommandType Application).Source
    foreach ($Tool in @('pgomgr.exe', 'pgort140.dll', 'dumpbin.exe')) {
        if (-not (Test-Path -LiteralPath (Join-Path $ToolDirectory $Tool))) { throw "Missing $Tool in $ToolDirectory." }
    }
    $Images = @('feather', 'feathervm', 'featherc', 'benchmarks\runtime-bench')
    $TrainingArtifacts = @()
    $PreviousProfilePath = $env:VCPROFILE_PATH

    try {
        Write-Host 'Building instrumented executables'
        # A retry after interrupted training must start with fresh matching images and databases.
        $env:VCPROFILE_PATH = $null
        foreach ($Image in $Images) {
            $Base = Join-Path $Build $Image
            foreach ($Path in @("$Base.exe", "$Base.pgd")) {
                if (Test-Path -LiteralPath $Path) { Remove-Item -LiteralPath $Path }
            }
        }
        Invoke-Checked meson ($CompileArguments + @('feather', 'featherc', 'feathervm', 'runtime-bench',
            'stdio-declarations', 'time-declarations', 'text-declarations'))

        Write-Host 'Training and merging profiles'
        # Exclude counters from earlier runs and the build-time declaration exports.
        foreach ($Image in $Images) {
            $Base = Join-Path $Build $Image
            Get-ChildItem -LiteralPath (Split-Path $Base) -Filter "$(Split-Path $Base -Leaf)!*.pgc" -File | Remove-Item
        }
        foreach ($Workload in @('mixed\workloads.fe', 'extended\workloads.fe', 'pgo\features.fe')) {
            $Source = Join-Path "$SourceDirectory\benchmarks" $Workload
            $Bytecode = Join-Path $Build ("training-" + [guid]::NewGuid().ToString('N') + '.fbc')
            $TrainingArtifacts += $Bytecode
            Invoke-Checked "$Build\feather.exe" @('run', $Source)
            Invoke-Checked "$Build\featherc.exe" @($Source, '-o', $Bytecode)
            Invoke-Checked "$Build\feathervm.exe" @($Bytecode)
        }
        Invoke-Checked "$Build\benchmarks\runtime-bench.exe" @()
        foreach ($Image in $Images) {
            $Base = Join-Path $Build $Image
            $Counters = @(Get-ChildItem -LiteralPath (Split-Path $Base) -Filter "$(Split-Path $Base -Leaf)!*.pgc" -File)
            if (-not $Counters.Count -or @($Counters | Where-Object Length -eq 0).Count) { throw "Missing training data for $Image." }
            Invoke-Checked "$ToolDirectory\pgomgr.exe" (@('/merge') + $Counters.FullName + "$Base.pgd")
            if ((Get-Item -LiteralPath "$Base.pgd").Length -eq 0) { throw "Empty profile for $Image." }
            # /USEPROFILE automatically tries to merge any remaining counters.
            $Counters | Remove-Item
        }

        Write-Host 'Linking with trained profiles and LTO'
        Invoke-Checked meson @('configure', $Build, '-Dmsvc_pgo=use')
        Invoke-Checked meson $CompileArguments
        Invoke-Checked meson ($CompileArguments + 'runtime-bench')
        foreach ($Image in $Images) {
            $Imports = Invoke-Checked "$ToolDirectory\dumpbin.exe" @('/nologo', '/imports', "$Build\$Image.exe")
            if ($Imports -match 'pgort\d+\.dll') { throw "Instrumentation remains in $Image." }
        }
    } finally {
        $env:VCPROFILE_PATH = $PreviousProfilePath
        foreach ($Bytecode in $TrainingArtifacts) {
            if (Test-Path -LiteralPath $Bytecode) { Remove-Item -LiteralPath $Bytecode }
        }
    }
}

if ($UsePgo) { Build-WithPgo } else { Invoke-Checked meson $CompileArguments }
if (-not $SkipTests -and $Settings.build_cli -eq 'true' -and $Settings.build_tests -eq 'true') {
    Write-Host 'Testing build'
    $TestArguments = @('test', '-C', $Build, '--no-rebuild', '--print-errorlogs')
    if ($Jobs -gt 0) { $TestArguments += @('--num-processes', $Jobs.ToString()) }
    Invoke-Checked meson $TestArguments
}
Write-Host "ProjectFeather $Configuration build is ready at $Build"
