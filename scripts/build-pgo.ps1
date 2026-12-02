[CmdletBinding()]
param(
    [string]$BuildDirectory,
    [switch]$WithoutDebugger,
    [switch]$WithoutFfi,
    [ValidateRange(0, 1024)]
    [int]$Jobs = 0,
    [switch]$SkipTests
)

$ErrorActionPreference = 'Stop'
$SourceDirectory = (Get-Item -LiteralPath $PSScriptRoot).Parent.FullName
if ([string]::IsNullOrWhiteSpace($BuildDirectory)) {
    $Configuration = if ($WithoutDebugger) { 'release-pgo-nodebug' } else { 'release-pgo' }
    if ($WithoutFfi) { $Configuration += '-noffi' }
    $BuildDirectory = Join-Path $PSScriptRoot "..\build\$Configuration"
}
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
$ToolDirectory = Split-Path (Get-Command cl.exe -CommandType Application).Source
foreach ($Tool in @('pgomgr.exe', 'pgort140.dll', 'dumpbin.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $ToolDirectory $Tool))) { throw "Missing $Tool in $ToolDirectory." }
}

$DebuggerOption = if ($WithoutDebugger) { 'false' } else { 'true' }
$FfiOption = if ($WithoutFfi) { 'disabled' } else { 'auto' }
$SetupArguments = @('setup', $Build, $SourceDirectory, '--buildtype=release', '-Doptimization=3',
    '-Db_lto=true', '-Db_ndebug=true', "-Ddebugger=$DebuggerOption", "-Dffi=$FfiOption")
$CompileArguments = @('compile', '-C', $Build)
if ($Jobs -gt 0) { $CompileArguments += @('--jobs', $Jobs.ToString()) }
$Images = @('feather', 'feathervm', 'featherc', 'benchmarks\runtime-bench')
$TrainingArtifacts = @()
$PreviousProfilePath = $env:VCPROFILE_PATH

try {
    Write-Host '1/4  Generate instrumented executables'
    $Configure = $SetupArguments + '-Dmsvc_pgo=generate'
    if (Test-Path -LiteralPath (Join-Path $Build 'meson-private\coredata.dat')) { $Configure += '--reconfigure' }
    Invoke-Checked meson $Configure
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

    Write-Host '2/4  Train and merge profiles'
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

    Write-Host '3/4  Link with trained profiles and LTO'
    Invoke-Checked meson ($SetupArguments + @('--reconfigure', '-Dmsvc_pgo=use'))
    Invoke-Checked meson $CompileArguments
    Invoke-Checked meson ($CompileArguments + 'runtime-bench')
    foreach ($Image in $Images) {
        $Imports = Invoke-Checked "$ToolDirectory\dumpbin.exe" @('/nologo', '/imports', "$Build\$Image.exe")
        if ($Imports -match 'pgort\d+\.dll') { throw "Instrumentation remains in $Image." }
    }

    if (-not $SkipTests) {
        Write-Host '4/4  Test optimized build'
        $TestArguments = @('test', '-C', $Build, '--no-rebuild', '--print-errorlogs')
        if ($Jobs -gt 0) { $TestArguments += @('--num-processes', $Jobs.ToString()) }
        Invoke-Checked meson $TestArguments
    }
} finally {
    $env:VCPROFILE_PATH = $PreviousProfilePath
    foreach ($Bytecode in $TrainingArtifacts) {
        if (Test-Path -LiteralPath $Bytecode) { Remove-Item -LiteralPath $Bytecode }
    }
}
Write-Host "ProjectFeather PGO release build is ready at $Build"
