param(
    $Compiler,
    $Feather,
    $Vm,
    $Invalid,
    $LlvmPlugin,
    [Parameter(ValueFromRemainingArguments)]$SharedDeps
)
$ErrorActionPreference = 'Stop'
$Compiler, $Feather, $Vm, $Invalid, $LlvmPlugin = @($Compiler, $Feather, $Vm, $Invalid, $LlvmPlugin) | ForEach-Object { (Resolve-Path $_).Path }
$ResolvedDeps = @()
if ($SharedDeps) {
    $ResolvedDeps = @($SharedDeps | ForEach-Object { (Resolve-Path $_).Path })
}
$Temp = Join-Path ([IO.Path]::GetTempPath()) ('feather aot ' + [guid]::NewGuid())
$Source = New-Item -Type Directory (Join-Path $Temp 'project')
$Run = New-Item -Type Directory (Join-Path $Temp 'isolated')
function Invoke-Process($Bin, $Arguments) {
    $Info = New-Object System.Diagnostics.ProcessStartInfo
    $Info.FileName = $Bin
    $Info.WorkingDirectory = (Get-Location).ProviderPath
    # These arguments are switches and filenames, including paths with spaces.
    $Info.Arguments = ($Arguments | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $Info.UseShellExecute = $false
    $Info.CreateNoWindow = $true
    $Info.RedirectStandardOutput = $true
    $Info.RedirectStandardError = $true
    $Process = [Diagnostics.Process]::Start($Info)
    try {
        $ErrTask = $Process.StandardError.ReadToEndAsync()
        $Output = $Process.StandardOutput.ReadToEnd()
        $Process.WaitForExit()
        return @{ ExitCode = $Process.ExitCode; StdOut = $Output; StdErr = $ErrTask.GetAwaiter().GetResult() }
    } finally { $Process.Dispose() }
}
function Invoke-Checked($Bin, $Arguments, $Expected = '') {
    $Result = Invoke-Process $Bin $Arguments
    if ($Expected.Length) { $Expected += [Environment]::NewLine }
    # Runtime invocations pass Expected explicitly to check program output.
    if ($Result.ExitCode -ne 0 -or ($PSBoundParameters.ContainsKey('Expected') -and $Result.StdOut -cne $Expected)) {
        throw "$Bin $Arguments returned $($Result.ExitCode) and '$($Result.StdOut)' (stderr: '$($Result.StdErr)'), expected '$Expected'"
    }
}
try {
    Push-Location $Source
    try {
        'export def Twice(n:number):number { return n * 2; }' | Set-Content a.fe -Encoding ascii
        # Isolated featherc WITHOUT feather_llvm.dll: bytecode compile works, AOT modes fail gracefully.
        $IsolatedCompiler = Join-Path $Run (Split-Path -Leaf $Compiler)
        Copy-Item $Compiler $IsolatedCompiler
        foreach ($Dep in $ResolvedDeps) { Copy-Item $Dep $Run }
        Invoke-Checked $IsolatedCompiler @('a.fe', '-o', 'isolated.fbc', '--symbols', 'isolated.fbs')
        foreach ($Mode in @(@('--aot', 'isolated.fbc', '-o', 'no-llvm.fnc'), @('--build-standalone', 'a.fe', '-o', 'no-llvm.exe'))) {
            $Missing = Invoke-Process $IsolatedCompiler $Mode
            if ($Missing.ExitCode -eq 0 -or $Missing.StdErr -notmatch 'AOT compilation is unavailable') {
                throw "Expected AOT unavailable error for '$($Mode -join ' ')', got exit=$($Missing.ExitCode) stderr='$($Missing.StdErr)'"
            }
        }
        # Now provide feather_llvm plugin next to isolated featherc and verify AOT succeeds.
        Copy-Item $LlvmPlugin $Run
        $Dump = Invoke-Process $IsolatedCompiler @('--aot', '--dump-ir=Twice', '--cpu=native', 'isolated.fbc', '-o', 'isolated.fnc')
        if ($Dump.ExitCode -ne 0) { throw $Dump.StdErr }
        foreach ($Marker in @('Optimized Feather IR', 'Pre-O3 LLVM IR', 'internal fastcc', 'Post-O3 LLVM IR',
                               'Target assembly', 'Begin function Twice.ssa')) {
            if (!$Dump.StdErr.Contains($Marker)) { throw "missing $Marker in bytecode diagnostic dump" }
        }
        $Quiet = Invoke-Process $Compiler @('--aot', '--cpu=v3', 'a.fe', '-o', 'v3.fnc')
        if ($Quiet.ExitCode -ne 0 -or $Quiet.StdErr.Length) { throw "unexpected v3 compiler output: $($Quiet.StdErr)" }
        $InvalidCpu = Invoke-Process $Compiler @('--aot', '--cpu=invalid', 'a.fe')
        if ($InvalidCpu.ExitCode -eq 0) { throw 'accepted unknown CPU' }
        # Keep 160 values live across allocation to exercise large SSA frames in a freestanding FNC.
        $Params = (0..159 | ForEach-Object { "p$_" }) -join ','
        $TypedParams = (0..159 | ForEach-Object { "p${_}: string" }) -join ','
        $Values = (0..159 | ForEach-Object { '"v' + $_ + '"' }) -join ','
        @"
import io from "stdio";
def Wide($TypedParams) { var o = object(); o.value = [$Params]; return (o.value as Array<string>)[159]; }
def main() { io.Console.PrintLine(Wide($Values)); }
"@ | Set-Content wide.fe -Encoding ascii
        Invoke-Checked $Compiler @('--aot', 'wide.fe', '-o', 'wide.fnc')
        Invoke-Checked $Compiler @('--aot', '--keep-bytecode', 'wide.fe', '-o', 'wide-bc.fnc')
        Invoke-Checked $Vm @('--jit=off', 'wide.fnc') 'v159'
        Invoke-Checked $Vm @('--jit=off', 'wide-bc.fnc') 'v159'
        if ((Get-Item wide.fnc).Length -ge (Get-Item wide-bc.fnc).Length) {
            throw "expected bytecode-free wide.fnc ($((Get-Item wide.fnc).Length)) < wide-bc.fnc ($((Get-Item wide-bc.fnc).Length))"
        }
        'import a from "./a"; export def Four(n:number):number { return a.Twice(a.Twice(n)); }' | Set-Content b.fe -Encoding ascii
        'import stdio; import a from "./a"; import b from "./b"; def main() { stdio.Console.PrintLine(a.Twice(3) + b.Four(9)); }' | Set-Content entry.fe -Encoding ascii
        Invoke-Checked $Feather @('run', '--jit=off', 'entry.fe') '42'
        foreach ($Name in @('a', 'b', 'entry')) {
            Invoke-Checked $Compiler @("$Name.fe", '-o', "$Name.fbc")
            Invoke-Checked $Compiler @('--aot', "$Name.fe")
            Copy-Item "$Name.fnc" $Run
        }
        Invoke-Checked $Compiler @('--aot', 'entry.fbc', '-o', 'compiled.fnc')
        $Mixed = New-Item -Type Directory (Join-Path $Temp 'mixed')
        Copy-Item b.fnc,a.fbc $Mixed
        'import b from "./b.fnc"; import stdio; def main() { stdio.Console.PrintLine(b.Four(10)); }' | Set-Content (Join-Path $Mixed 'root.fe') -Encoding ascii
        Invoke-Checked $Feather @('run', (Join-Path $Mixed 'root.fe')) '40'
        Copy-Item compiled.fnc $Run
    } finally { Pop-Location }
    Push-Location $Run
    try {
        foreach ($File in @('entry.fnc', 'compiled.fnc')) {
            Invoke-Checked $Feather @('run', $File) '42'
            Invoke-Checked $Vm @($File) '42'
        }
        'import a from "./a.fnc"; import stdio; def main() { stdio.Console.PrintLine(a.Twice(21)); }' | Set-Content mixed.fe -Encoding ascii
        Invoke-Checked $Feather @('run', 'mixed.fe') '42'
        'invalid' | Set-Content invalid.fnc -Encoding ascii
        Copy-Item $Invalid mismatch.fnc
        foreach ($Bad in @('invalid.fnc','mismatch.fnc')) {
            $Failed = Invoke-Process $Vm @($Bad)
            if ($Failed.ExitCode -ne 1) { throw "$Bad returned $($Failed.ExitCode)" }
            if ($Bad -eq 'mismatch.fnc' -and $Failed.StdErr -notmatch 'incompatible .fnc format, target or runtime ABI') {
                throw 'missing ABI mismatch diagnostic'
            }
        }
    } finally { Pop-Location }
} finally {
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($Temp))).TrimEnd('\', '/') -eq [IO.Path]::GetTempPath().TrimEnd('\', '/')) {
        Remove-Item -LiteralPath $Temp -Recurse -Force
    }
}
