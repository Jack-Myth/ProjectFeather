param($Compiler, $Feather, $Vm, $Invalid)
$ErrorActionPreference = 'Stop'
$Compiler, $Feather, $Vm, $Invalid = @($Compiler, $Feather, $Vm, $Invalid) | ForEach-Object { (Resolve-Path $_).Path }
$Temp = Join-Path ([IO.Path]::GetTempPath()) ('feather aot ' + [guid]::NewGuid())
$Source = New-Item -Type Directory (Join-Path $Temp 'project')
$Run = New-Item -Type Directory (Join-Path $Temp 'isolated')
function Invoke-Checked($Bin, $Arguments, $Expected = '') {
    $Info = New-Object System.Diagnostics.ProcessStartInfo
    $Info.FileName = $Bin
    $Info.WorkingDirectory = (Get-Location).ProviderPath
    # These arguments are switches and Windows filenames, including paths with spaces.
    $Info.Arguments = ($Arguments | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $Info.UseShellExecute = $false
    $Info.CreateNoWindow = $true
    $Info.RedirectStandardOutput = $true
    $Process = [Diagnostics.Process]::Start($Info)
    try {
        $Output = $Process.StandardOutput.ReadToEnd()
        $Process.WaitForExit()
        if ($Expected.Length) { $Expected += "`r`n" }
        # Native linkers can report successful LTCG progress on stdout.
        # Runtime invocations pass Expected explicitly to check program output.
        if ($Process.ExitCode -ne 0 -or ($PSBoundParameters.ContainsKey('Expected') -and $Output -cne $Expected)) {
            throw "$Bin $Arguments returned $($Process.ExitCode) and '$Output', expected '$Expected'"
        }
    } finally { $Process.Dispose() }
}
try {
    Push-Location $Source
    try {
        'export def Twice(n) { return n * 2; }' | Set-Content a.fe -Encoding ascii
        $BytecodeCompiler = Join-Path $Run 'featherc.exe'
        Copy-Item $Compiler $BytecodeCompiler
        Invoke-Checked $BytecodeCompiler @('a.fe', '-o', 'isolated.fbc', '--symbols', 'isolated.fbs')
        $Disabled = Start-Process -FilePath $BytecodeCompiler -ArgumentList '--aot','a.fe' -PassThru -Wait -WindowStyle Hidden -RedirectStandardError disabled.log
        if ($Disabled.ExitCode -ne 1 -or !(Select-String -Quiet -Path disabled.log -Pattern 'AOT unavailable')) {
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
        Invoke-Checked $Compiler @('--aot', '--exe', 'entry.fe', 'a.fe', '-o', 'app.exe')
        'import a; import stdio; def main() { stdio.Console.PrintLine(a.Twice(21)); }' | Set-Content bare.fe -Encoding ascii
        Invoke-Checked $Compiler @('--aot', '--exe', 'bare.fe', 'a.fe', '-o', 'named.exe')
        $Bytecode = New-Item -Type Directory (Join-Path $Temp 'bytecode')
        Copy-Item *.fbc $Bytecode
        Invoke-Checked $Compiler @('--aot', '--standalone', (Join-Path $Bytecode 'entry.fbc'), '-o', 'packed.exe')
        Invoke-Checked $Compiler @('--aot', 'entry.fbc', '-o', 'compiled.fnc')
        $Mixed = New-Item -Type Directory (Join-Path $Temp 'mixed')
        Copy-Item b.fnc,a.fbc $Mixed
        'import b from "./b.fnc"; import stdio; def main() { stdio.Console.PrintLine(b.Four(10)); }' | Set-Content (Join-Path $Mixed 'root.fe') -Encoding ascii
        Invoke-Checked $Feather @('run', (Join-Path $Mixed 'root.fe')) '40'
        Copy-Item compiled.fnc $Run
        Copy-Item app.exe,packed.exe,named.exe $Temp
    } finally { Pop-Location }
    Push-Location $Run
    try {
        foreach ($File in @('entry.fnc', 'compiled.fnc')) {
            Invoke-Checked $Feather @('run', $File) '42'
            Invoke-Checked $Vm @($File) '42'
        }
        'import a from "./a.fnc"; import stdio; def main() { stdio.Console.PrintLine(a.Twice(21)); }' | Set-Content mixed.fe -Encoding ascii
        Invoke-Checked $Feather @('run', 'mixed.fe') '42'
        Invoke-Checked $Compiler @('--aot', '--exe', 'mixed.fe', '-o', (Join-Path $Temp 'mixed.exe'))
        'invalid' | Set-Content invalid.fnc -Encoding ascii
        Copy-Item $Invalid mismatch.fnc
        foreach ($Bad in @('invalid.fnc','mismatch.fnc')) {
            $Process = Start-Process -FilePath $Vm -ArgumentList $Bad -PassThru -Wait -WindowStyle Hidden -RedirectStandardError bad.log
            if ($Process.ExitCode -ne 1) { throw "$Bad returned $($Process.ExitCode)" }
            if ($Bad -eq 'mismatch.fnc' -and !(Select-String -Quiet -Path bad.log -Pattern 'incompatible')) {
                throw 'missing ABI mismatch diagnostic'
            }
        }
    } finally { Pop-Location }
    foreach ($App in @('app.exe','packed.exe','named.exe','mixed.exe')) {
        $Isolated = New-Item -Type Directory (Join-Path $Temp ([guid]::NewGuid()))
        Copy-Item (Join-Path $Temp $App) $Isolated
        Push-Location $Isolated
        try { Invoke-Checked (Join-Path $Isolated $App) @() '42' }
        finally { Pop-Location }
    }
} finally {
    if ((Split-Path -Parent ([IO.Path]::GetFullPath($Temp))).TrimEnd('\') -eq [IO.Path]::GetTempPath().TrimEnd('\')) {
        Remove-Item -LiteralPath $Temp -Recurse -Force
    }
}
