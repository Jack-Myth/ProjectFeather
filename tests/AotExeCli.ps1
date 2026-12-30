param(
    [Parameter(Mandatory)][string]$Featherc,
    [Parameter(Mandatory)][string]$RuntimeDir,
    [Parameter(Mandatory)][string]$FixturesDir,
    [Parameter(Mandatory)][string]$ModulesDir,
    [string]$SharedRuntimeDll = ''
)

$ErrorActionPreference = 'Stop'

function Write-Utf8NoBom {
    param([string]$Path, [string]$Text)
    [System.IO.File]::WriteAllText($Path, $Text, [System.Text.UTF8Encoding]::new($false))
}

function Invoke-Checked {
    param([string]$Exe, [string[]]$Arguments)
    $Out = & $Exe @Arguments 2>&1
    if ($LASTEXITCODE -ne 0) {
        throw "Command failed ($LASTEXITCODE): $Exe $($Arguments -join ' ')`n$Out"
    }
    return ($Out -join "`n").Trim()
}

$Work = Join-Path ([System.IO.Path]::GetTempPath()) ("feather-exe-test-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Work | Out-Null

try {
    # 1. Standalone multi-module executable (zero .dll/.fe/.fbc/.fnc files in runtime dir)
    $OopRunDir = Join-Path $Work 'oop-run'
    New-Item -ItemType Directory -Path $OopRunDir | Out-Null
    $OopExe = Join-Path $OopRunDir 'oop-main.exe'
    Invoke-Checked $Featherc @('--build-standalone', (Join-Path $FixturesDir 'oop-main.fe'), '-o', $OopExe, '--runtime-dir', $RuntimeDir) | Out-Null
    if ((Get-ChildItem $OopRunDir -File | Where-Object { $_.Extension -in '.dll', '.fe', '.fbc', '.fnc' }).Count -ne 0) {
        throw 'Expected zero DLL/script/bytecode/.fnc files in standalone oop-run directory'
    }
    Invoke-Checked $OopExe @() | Out-Null
    Write-Output "standalone oop-main.exe size: $((Get-Item $OopExe).Length) B"

    # 2. Multi-threaded threads cross-VM static module loading (zero script/.fnc files on disk)
    $ThreadsRunDir = Join-Path $Work 'threads-run'
    $ThreadsModules = Join-Path $ThreadsRunDir 'modules'
    New-Item -ItemType Directory -Path $ThreadsModules | Out-Null
    if ($SharedRuntimeDll) { Copy-Item $SharedRuntimeDll $ThreadsRunDir }
    Copy-Item (Join-Path $ModulesDir 'threads.felib.dll') $ThreadsModules
    Copy-Item (Join-Path $ModulesDir 'stdio.felib.dll') $ThreadsModules
    $ThreadsExe = Join-Path $ThreadsRunDir 'threads-root.exe'
    Invoke-Checked $Featherc @('--build-standalone', (Join-Path $FixturesDir 'threads-root.fe'), '-o', $ThreadsExe, '--runtime-dir', $RuntimeDir) | Out-Null
    if ((Get-ChildItem $ThreadsRunDir -Recurse -File | Where-Object { $_.Extension -in '.fe', '.fbc', '.fnc' }).Count -ne 0) {
        throw 'Expected zero script/bytecode/.fnc files in standalone threads-run directory'
    }
    $ThreadsOut = Invoke-Checked $ThreadsExe @()
    if ($ThreadsOut -ne 'thread messages dispatched') {
        throw "Unexpected threads-root.exe output: '$ThreadsOut'"
    }
    Write-Output "standalone threads-root.exe size: $((Get-Item $ThreadsExe).Length) B"

    # 3. Hybrid standalone exe + dynamic external .fnc plugin hot-swap
    $HybridSrc = Join-Path $Work 'hybrid-src'
    $HybridRun = Join-Path $Work 'hybrid-run'
    $HybridModules = Join-Path $HybridRun 'modules'
    New-Item -ItemType Directory -Path $HybridSrc, $HybridModules | Out-Null
    if ($SharedRuntimeDll) { Copy-Item $SharedRuntimeDll $HybridRun }
    Copy-Item (Join-Path $ModulesDir 'stdio.felib.dll') $HybridModules

    $PluginSrc = Join-Path $HybridSrc 'plugin.fe'
    Write-Utf8NoBom $PluginSrc @'
export def Value(): number {
    return 11;
}
'@
    $PluginBuildFnc = Join-Path $HybridSrc 'plugin.fnc'
    Invoke-Checked $Featherc @('--aot', $PluginSrc, '-o', $PluginBuildFnc) | Out-Null

    $HostSrc = Join-Path $HybridSrc 'host.fe'
    Write-Utf8NoBom $HostSrc @'
import stdio;
import plugin from "./plugin.fnc";
def main() {
    stdio.Console.PrintLine(plugin.Value());
}
'@
    $HostExe = Join-Path $HybridRun 'host.exe'
    Invoke-Checked $Featherc @('--build-standalone', $HostSrc, '-o', $HostExe, '--runtime-dir', $RuntimeDir) | Out-Null
    Copy-Item $PluginBuildFnc (Join-Path $HybridRun 'plugin.fnc')

    $OutV1 = Invoke-Checked $HostExe @()
    if ($OutV1 -ne '11') {
        throw "Expected plugin v1 output '11', got '$OutV1'"
    }

    # Recompile typed plugin.fnc to v2 WITHOUT rebuilding host.exe: fingerprint mismatch must be reported cleanly
    Write-Utf8NoBom $PluginSrc @'
export def Value(): number {
    return 42;
}
'@
    Invoke-Checked $Featherc @('--aot', $PluginSrc, '-o', (Join-Path $HybridRun 'plugin.fnc')) | Out-Null
    $PrevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $MismatchOut = (& $HostExe 2>&1) -join "`n"
    $MismatchCode = $LASTEXITCODE
    $ErrorActionPreference = $PrevPref
    if ($MismatchCode -eq 0 -or $MismatchOut -notmatch 'module changed since compilation') {
        throw "Expected clean fingerprint mismatch error on recompiled typed plugin, got exit=$MismatchCode out='$MismatchOut'"
    }

    # 3b. Type-safe hot-swappable .fnc plugin via exported variable (no ImportedFunctions fingerprint baked in)
    $DynPluginSrc = Join-Path $HybridSrc 'dynamic-plugin.fe'
    Write-Utf8NoBom $DynPluginSrc @'
def Impl(): number { return 42; }
export var GetValue: ()->number = Impl;
'@
    $DynPluginBuildFnc = Join-Path $HybridSrc 'dynamic-plugin.fnc'
    Invoke-Checked $Featherc @('--aot', $DynPluginSrc, '-o', $DynPluginBuildFnc) | Out-Null

    $DynamicHostSrc = Join-Path $HybridSrc 'dyn-host.fe'
    Write-Utf8NoBom $DynamicHostSrc @'
import stdio;
import plugin from "./dynamic-plugin.fnc";
def main() {
    var fn = plugin.GetValue;
    stdio.Console.PrintLine(fn());
}
'@
    $DynHostExe = Join-Path $HybridRun 'dyn-host.exe'
    Invoke-Checked $Featherc @('--build-standalone', $DynamicHostSrc, '-o', $DynHostExe, '--runtime-dir', $RuntimeDir) | Out-Null
    Copy-Item $DynPluginBuildFnc (Join-Path $HybridRun 'dynamic-plugin.fnc')
    $DynOutV2 = Invoke-Checked $DynHostExe @()
    if ($DynOutV2 -ne '42') {
        throw "Expected dynamic plugin v2 output '42', got '$DynOutV2'"
    }
    Write-Utf8NoBom $DynPluginSrc @'
def Impl(): number { return 99; }
export var GetValue: ()->number = Impl;
'@
    Invoke-Checked $Featherc @('--aot', $DynPluginSrc, '-o', (Join-Path $HybridRun 'dynamic-plugin.fnc')) | Out-Null
    $DynOutV3 = Invoke-Checked $DynHostExe @()
    if ($DynOutV3 -ne '99') {
        throw "Expected dynamic plugin v3 output '99', got '$DynOutV3'"
    }

    # 4. Direct CLI argument forwarding (no -- required)
    $ArgsSrc = Join-Path $Work 'args-demo.fe'
    Write-Utf8NoBom $ArgsSrc @'
import stdio;
import os;
def main() {
    var args = os.Args();
    if (args.Length != 3) { throw Error("expected 3 args"); }
    stdio.Console.PrintLine(args[0] + "|" + args[1] + "|" + args[2]);
}
'@
    $ArgsRun = Join-Path $Work 'args-run'
    $ArgsModules = Join-Path $ArgsRun 'modules'
    New-Item -ItemType Directory -Path $ArgsModules | Out-Null
    if ($SharedRuntimeDll) { Copy-Item $SharedRuntimeDll $ArgsRun }
    Copy-Item (Join-Path $ModulesDir 'stdio.felib.dll') $ArgsModules
    Copy-Item (Join-Path $ModulesDir 'os.felib.dll') $ArgsModules
    $ArgsExe = Join-Path $ArgsRun 'args-demo.exe'
    Invoke-Checked $Featherc @('--build-standalone', $ArgsSrc, '-o', $ArgsExe, '--runtime-dir', $RuntimeDir) | Out-Null
    $ArgsOut = Invoke-Checked $ArgsExe @('alpha', '--beta', '123')
    if ($ArgsOut -ne 'alpha|--beta|123') {
        throw "Expected forwarded args 'alpha|--beta|123', got '$ArgsOut'"
    }

    # 5. Reject --build-standalone --keep-bytecode
    $PrevPref = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $RejectedOut = (& $Featherc '--build-standalone' '--keep-bytecode' $ArgsSrc '-o' (Join-Path $Work 'bad.exe') 2>&1) -join "`n"
    $RejectedCode = $LASTEXITCODE
    $ErrorActionPreference = $PrevPref
    if ($RejectedCode -eq 0 -or $RejectedOut -notmatch 'does not support --keep-bytecode') {
        throw "Expected --build-standalone --keep-bytecode to fail, got exit=$RejectedCode out='$RejectedOut'"
    }
}
finally {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $Work
}
