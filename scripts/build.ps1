param(
    [Alias('DebugBuild')][switch]$Debug,
    [Alias('WithoutPgo')][switch]$NoPgo,
    [string]$BuildDirectory,
    [ValidateSet('static', 'shared', 'both')][string]$Library = 'shared',
    [switch]$LibraryOnly,
    [switch]$WithoutCompiler,
    [switch]$WithoutModules,
    [string]$InstallPrefix,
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
          [-Library static|shared|both] [-LibraryOnly] [-WithoutCompiler] [-WithoutModules]
          [-InstallPrefix PATH] [-WithoutFfi] [-ProjectOnly] [-SkipTests] [-MesonOption KEY=VALUE,...] [-Help]

  Default          Full Windows x64 Release build with PGO, LTO, all modules,
                   JIT, AOT and tests. Requires MSVC and the LLVM 23+ SDK.
  -Debug           Debug build with symbols, assertions, no optimization, LTO or PGO.
  -NoPgo           Skip profile training. Release retains optimization and LTO.
  -BuildDirectory  Defaults to build/release or build/debug in the repository root.
                   Re-running the script reconfigures the same directory.
                   license.txt contains the notices for the configured build.
  -Jobs N          Parallel compile and test jobs, 0 (default) uses tool defaults.
  -Library         Build shared (default), static or both forms of libfeather.
  -LibraryOnly     Build libfeather without CLI, modules, tests or PGO.
  -WithoutCompiler Omit the source compiler and source tools.
  -WithoutModules  Skip native and script modules.
  -InstallPrefix   Install the configured SDK into PATH after building.
  -WithoutDebugger Disable debugger support and the TCP debugger executable.
  -WithoutFfi      Disable foreign calls and buffer pointer interop.
  -SkipTests       Build test targets but skip execution.
  -ProjectOnly     Omit project tests and fixtures from the build graph and skip execution.
                   PGO still builds and runs runtime-bench for profile training.
  -MesonOption     PowerShell string array of Meson options (alias -D).
                   Use key=value or -D key=value. One value per array element.
                   Options override defaults for this invocation.
  -Help            Show help before initializing any tools.

  build_cli=true   Build the CLI distribution alongside libfeather.
  compiler=true    Build the source compiler and its tools.
  debugger=true    Build the debugger CLI and bundle debugger support.
  build_modules=true Build native .felib and script modules.
  build_tests=true Build the project's tests and fixtures.
  jit=enabled      Build the AsmJit x86-64 JIT.
  aot=enabled      Build the .fnc loader and LLVM backend in featherc.
  build_vm_aot=false  Build the optional standalone interpreter-free feathervm-aot runner.
  ffi=auto         Enable foreign calls on Windows x64.
  type_contracts=auto  Check VM call contracts in Debug.
                   Feature values: enabled, disabled, auto. Booleans: true, false.
  llvm_prefix      LLVM 23+ SDK root. Set on first setup or put llvm-config on PATH.
  buildtype        release or debug. Debug also selects the build/debug directory.
  optimization     Release: 3, Debug: 0. b_lto and b_ndebug default to true for
                   Release and false for Debug. PGO requires b_lto=true.
  b_vscrt          md for compatibility with a Release LLVM SDK; can be overridden.
  msvc_pgo         Managed by the script (generate/use or off).

  .\scripts\build.ps1 -D 'llvm_prefix=C:/SDK/LLVM 21'
  .\scripts\build.ps1 -NoPgo -ProjectOnly
  .\scripts\build.ps1 -LibraryOnly -Library both -WithoutCompiler -WithoutDebugger -InstallPrefix C:/SDK/Feather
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
$Settings = [ordered]@{
    buildtype = $Configuration
    optimization = if ($Release) { '3' } else { '0' }
    b_lto = $Release.ToString().ToLowerInvariant()
    b_ndebug = $Release.ToString().ToLowerInvariant()
    b_vscrt = 'md'
    build_cli = 'true'
    default_library = $Library.ToLowerInvariant()
    compiler = (-not $WithoutCompiler).ToString().ToLowerInvariant()
    debugger = (-not $WithoutDebugger).ToString().ToLowerInvariant()
    ffi = if ($WithoutFfi) { 'disabled' } else { 'auto' }
    jit = 'enabled'
    aot = 'enabled'
    build_modules = (-not $WithoutModules).ToString().ToLowerInvariant()
    type_contracts = 'auto'
    build_tests = (-not $ProjectOnly).ToString().ToLowerInvariant()
}
if ($Settings.aot -eq 'enabled' -and $Settings.ffi -ne 'disabled') {
    $Settings['libffi:b_lto'] = 'false'
}
foreach ($Key in $Overrides.Keys) { $Settings[$Key] = $Overrides[$Key] }
if ($LibraryOnly) {
    $Settings.build_cli = 'false'
    $Settings.build_modules = 'false'
    $Settings.build_tests = 'false'
}
if ($InstallPrefix) {
    $Settings.prefix = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($InstallPrefix)
}
$UsePgo = $Release -and -not $NoPgo -and $Settings.compiler -eq 'true' -and
    $Settings.build_cli -eq 'true' -and $Settings.build_modules -eq 'true'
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
$Stage = if ($UsePgo) { 'generate' } else { 'off' }
$Options = @("-Dmsvc_pgo=$Stage")
foreach ($Key in $Settings.Keys) { $Options += "-D$Key=$($Settings[$Key])" }
$SetupArguments = @('setup', $Build, $SourceDirectory)
if (Test-Path -LiteralPath (Join-Path $Build 'meson-private/coredata.dat')) {
    # configure refreshes project option definitions before applying new -D arguments.
    $OptionInfo = Join-Path $Build 'meson-info/intro-buildoptions.json'
    Invoke-Checked meson (@('configure', $Build) + $Options)
    $Current = (Get-Content -LiteralPath $OptionInfo -Raw | ConvertFrom-Json).name
    # setup replays cmd_line.txt. Drop retired root options, preserving machine and subproject settings.
    $SavedArguments = Join-Path $Build 'meson-private/cmd_line.txt'
    $Lines = Get-Content -LiteralPath $SavedArguments
    $InOptions = $false
    $Kept = foreach ($Line in $Lines) {
        if ($Line -match '^\[(.+)\]$') { $InOptions = $Matches[1] -eq 'options' }
        if ($InOptions -and $Line -match '^(\w+)\s*=' -and $Matches[1] -notin $Current) { continue }
        $Line
    }
    if ($Kept.Count -ne $Lines.Count) { [IO.File]::WriteAllLines($SavedArguments, [string[]]$Kept) }
    $SetupArguments += '--reconfigure'
} else {
    $SetupArguments += $Options
}
Invoke-Checked meson $SetupArguments
$CompileArguments = @('compile', '-C', $Build)
if ($Jobs -gt 0) { $CompileArguments += @('--jobs', $Jobs.ToString()) }

function Build-WithPgo {
    $ToolDirectory = Split-Path (Get-Command cl.exe -CommandType Application).Source
    foreach ($Tool in @('pgomgr.exe', 'pgort140.dll', 'dumpbin.exe')) {
        if (-not (Test-Path -LiteralPath (Join-Path $ToolDirectory $Tool))) { throw "Missing $Tool in $ToolDirectory." }
    }
    $Images = @(
        @{ Base = 'feather'; Ext = '.exe' }
        @{ Base = 'feathervm'; Ext = '.exe' }
        @{ Base = 'featherc'; Ext = '.exe' }
        @{ Base = 'benchmarks\runtime-bench'; Ext = '.exe' }
    )
    if ($Settings.default_library -ne 'static') {
        $Images += @(
            @{ Base = 'libfeather'; Ext = '.dll' }
            @{ Base = 'feather_codegen'; Ext = '.dll' }
            @{ Base = 'feather_compiler'; Ext = '.dll' }
        )
    }
    $TrainingArtifacts = @()
    $PreviousProfilePath = $env:VCPROFILE_PATH
    $PreviousPath = $env:PATH

    try {
        Write-Host 'Building instrumented executables'
        # A retry after interrupted training must start with fresh matching images and databases.
        $env:VCPROFILE_PATH = $null
        $env:PATH = "$Build;$PreviousPath"
        foreach ($Image in $Images) {
            $Base = Join-Path $Build $Image.Base
            foreach ($Path in @("$Base$($Image.Ext)", "$Base.pgd")) {
                if (Test-Path -LiteralPath $Path) { Remove-Item -LiteralPath $Path }
            }
        }
        $InstrumentedTargets = @('feather', 'featherc', 'feathervm', 'runtime-bench',
            'stdio-declarations', 'time-declarations', 'text-declarations', 'json-declarations', 'os-declarations')
        if ($Settings.aot -eq 'enabled') { $InstrumentedTargets += 'feather_llvm' }
        Invoke-Checked meson ($CompileArguments + $InstrumentedTargets)

        Write-Host 'Training and merging profiles'
        # Exclude counters from earlier runs and the build-time declaration exports.
        foreach ($Image in $Images) {
            $Base = Join-Path $Build $Image.Base
            Get-ChildItem -LiteralPath (Split-Path $Base) -Filter "$(Split-Path $Base -Leaf)!*.pgc" -File | Remove-Item
        }
        foreach ($Workload in @('mixed\workloads.fe', 'extended\workloads.fe', 'pgo\features.fe', 'comprehensive\workloads.fe')) {
            $Source = Join-Path "$SourceDirectory\benchmarks" $Workload
            $Token = [guid]::NewGuid().ToString('N')
            $Bytecode = Join-Path $Build "training-$Token.fbc"
            $TrainingArtifacts += $Bytecode
            Invoke-Checked "$Build\feather.exe" @('run', '--jit=off', $Source)
            Invoke-Checked "$Build\featherc.exe" @($Source, '-o', $Bytecode)
            Invoke-Checked "$Build\feathervm.exe" @('--jit=off', $Bytecode)
            if ($Settings.jit -ne 'disabled') {
                Invoke-Checked "$Build\feather.exe" @('run', $Source)
                Invoke-Checked "$Build\feathervm.exe" @($Bytecode)
            }
            if ($Settings.aot -eq 'enabled') {
                $NativeImage = Join-Path $Build "training-$Token.fnc"
                $TrainingArtifacts += $NativeImage
                Invoke-Checked "$Build\featherc.exe" @('--aot', $Source, '-o', $NativeImage)
                Invoke-Checked "$Build\feathervm.exe" @($NativeImage)
                Invoke-Checked "$Build\feather.exe" @('run', $NativeImage)
            }
        }
        Invoke-Checked "$Build\benchmarks\runtime-bench.exe" @('--jit=off')
        if ($Settings.jit -ne 'disabled') {
            Invoke-Checked "$Build\benchmarks\runtime-bench.exe" @()
        }
        foreach ($Image in $Images) {
            $Base = Join-Path $Build $Image.Base
            $Counters = @(Get-ChildItem -LiteralPath (Split-Path $Base) -Filter "$(Split-Path $Base -Leaf)!*.pgc" -File)
            if (-not $Counters.Count -or @($Counters | Where-Object Length -eq 0).Count) { throw "Missing training data for $($Image.Base)$($Image.Ext)." }
            Invoke-Checked "$ToolDirectory\pgomgr.exe" (@('/merge') + $Counters.FullName + "$Base.pgd")
            if ((Get-Item -LiteralPath "$Base.pgd").Length -eq 0) { throw "Empty profile for $($Image.Base)$($Image.Ext)." }
            # /USEPROFILE automatically tries to merge any remaining counters.
            $Counters | Remove-Item
        }

        Write-Host 'Linking with trained profiles and LTO'
        Invoke-Checked meson @('configure', $Build, '-Dmsvc_pgo=use')
        Invoke-Checked meson $CompileArguments
        Invoke-Checked meson ($CompileArguments + 'runtime-bench')
        foreach ($Image in $Images) {
            $Binary = "$Build\$($Image.Base)$($Image.Ext)"
            $Imports = Invoke-Checked "$ToolDirectory\dumpbin.exe" @('/nologo', '/imports', $Binary)
            if ($Imports -match 'pgort\d+\.dll') { throw "Instrumentation remains in $($Image.Base)$($Image.Ext)." }
        }
    } finally {
        $env:VCPROFILE_PATH = $PreviousProfilePath
        $env:PATH = $PreviousPath
        foreach ($Bytecode in $TrainingArtifacts) {
            if (Test-Path -LiteralPath $Bytecode) { Remove-Item -LiteralPath $Bytecode }
        }
    }
}

if ($UsePgo) { Build-WithPgo } else { Invoke-Checked meson $CompileArguments }
if (-not $SkipTests -and $Settings.build_cli -eq 'true' -and $Settings.build_tests -eq 'true') {
    Write-Host 'Testing build'
    $TestArguments = @('test', '-C', $Build, '--print-errorlogs', '--suite', 'project-feather')
    if ($Jobs -gt 0) { $TestArguments += @('--num-processes', $Jobs.ToString()) }
    Invoke-Checked meson $TestArguments
}
if ($InstallPrefix) { Invoke-Checked meson @('install', '-C', $Build, '--no-rebuild') }
Write-Host "ProjectFeather $Configuration build is ready at $Build"
