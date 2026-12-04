param($Compiler, $Feather, $Vm, $Invalid)
$ErrorActionPreference = 'Stop'
$Compiler, $Feather, $Vm, $Invalid = @($Compiler, $Feather, $Vm, $Invalid) | ForEach-Object { (Resolve-Path $_).Path }
$Exe = [IO.Path]::GetExtension($Compiler)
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
    # Native linkers can report successful LTCG progress on stdout.
    # Runtime invocations pass Expected explicitly to check program output.
    if ($Result.ExitCode -ne 0 -or ($PSBoundParameters.ContainsKey('Expected') -and $Result.StdOut -cne $Expected)) {
        throw "$Bin $Arguments returned $($Result.ExitCode) and '$($Result.StdOut)' (stderr: '$($Result.StdErr)'), expected '$Expected'"
    }
}
try {
    Push-Location $Source
    try {
        'export def Twice(n) { return n * 2; }' | Set-Content a.fe -Encoding ascii
        $BytecodeCompiler = Join-Path $Run (Split-Path -Leaf $Compiler)
        Copy-Item $Compiler $BytecodeCompiler
        Invoke-Checked $BytecodeCompiler @('a.fe', '-o', 'isolated.fbc', '--symbols', 'isolated.fbs')
        $Disabled = Invoke-Process $BytecodeCompiler @('--aot', 'a.fe')
        if ($Disabled.ExitCode -ne 1 -or $Disabled.StdErr -notmatch 'AOT unavailable') {
            throw 'Expected missing AOT backend diagnostic'
        }
        'import a from "./a"; export def Four(n) { return a.Twice(a.Twice(n)); }' | Set-Content b.fe -Encoding ascii
        'import stdio; import a from "./a"; import b from "./b"; def main() { stdio.Console.PrintLine(a.Twice(3) + b.Four(9)); }' | Set-Content entry.fe -Encoding ascii
        Invoke-Checked $Feather @('run', '--jit=off', 'entry.fe') '42'
        foreach ($Name in @('a', 'b', 'entry')) {
            Invoke-Checked $Compiler @("$Name.fe", '-o', "$Name.fbc")
            Invoke-Checked $Compiler @('--aot', "$Name.fe")
            Copy-Item "$Name.fnc" $Run
        }
        Invoke-Checked $Compiler @('--aot', '--exe', 'entry.fe', 'a.fe', '-o', "app$Exe")
        'import a; import stdio; def main() { stdio.Console.PrintLine(a.Twice(21)); }' | Set-Content bare.fe -Encoding ascii
        Invoke-Checked $Compiler @('--aot', '--exe', 'bare.fe', 'a.fe', '-o', "named$Exe")
        $Bytecode = New-Item -Type Directory (Join-Path $Temp 'bytecode')
        Copy-Item *.fbc $Bytecode
        Invoke-Checked $Compiler @('--aot', '--standalone', (Join-Path $Bytecode 'entry.fbc'), '-o', "packed$Exe")
        Invoke-Checked $Compiler @('--aot', 'entry.fbc', '-o', 'compiled.fnc')
        $Mixed = New-Item -Type Directory (Join-Path $Temp 'mixed')
        Copy-Item b.fnc,a.fbc $Mixed
        'import b from "./b.fnc"; import stdio; def main() { stdio.Console.PrintLine(b.Four(10)); }' | Set-Content (Join-Path $Mixed 'root.fe') -Encoding ascii
        Invoke-Checked $Feather @('run', (Join-Path $Mixed 'root.fe')) '40'
        Copy-Item compiled.fnc $Run
        Copy-Item "app$Exe","packed$Exe","named$Exe" $Temp
    } finally { Pop-Location }
    Push-Location $Run
    try {
        foreach ($File in @('entry.fnc', 'compiled.fnc')) {
            Invoke-Checked $Feather @('run', $File) '42'
            Invoke-Checked $Vm @($File) '42'
        }
        'import a from "./a.fnc"; import stdio; def main() { stdio.Console.PrintLine(a.Twice(21)); }' | Set-Content mixed.fe -Encoding ascii
        Invoke-Checked $Feather @('run', 'mixed.fe') '42'
        Invoke-Checked $Compiler @('--aot', '--exe', 'mixed.fe', '-o', (Join-Path $Temp "mixed-app$Exe"))
        'invalid' | Set-Content invalid.fnc -Encoding ascii
        Copy-Item $Invalid mismatch.fnc
        foreach ($Bad in @('invalid.fnc','mismatch.fnc')) {
            $Failed = Invoke-Process $Vm @($Bad)
            if ($Failed.ExitCode -ne 1) { throw "$Bad returned $($Failed.ExitCode)" }
            if ($Bad -eq 'mismatch.fnc' -and $Failed.StdErr -notmatch 'incompatible') {
                throw 'missing ABI mismatch diagnostic'
            }
        }
    } finally { Pop-Location }
    foreach ($App in @("app$Exe","packed$Exe","named$Exe","mixed-app$Exe")) {
        $Isolated = New-Item -Type Directory (Join-Path $Temp ([guid]::NewGuid()))
        Copy-Item (Join-Path $Temp $App) $Isolated
        Push-Location $Isolated
        try { Invoke-Checked (Join-Path $Isolated $App) @() '42' }
        finally { Pop-Location }
    }
} finally {
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($Temp))).TrimEnd('\', '/') -eq [IO.Path]::GetTempPath().TrimEnd('\', '/')) {
        Remove-Item -LiteralPath $Temp -Recurse -Force
    }
}
