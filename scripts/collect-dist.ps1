[CmdletBinding()]
param(
    [string]$BuildDirectory,
    [string]$OutputDirectory
)

# Collect existing Meson products and replace collector-owned output directories.
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (-not $PSBoundParameters.ContainsKey('OutputDirectory')) {
    $OutputDirectory = Join-Path $PSScriptRoot '..\dist'
}

function FullPath([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path)) {
        throw 'Directory arguments must not be empty.'
    }
    return [IO.Path]::GetFullPath($Path).TrimEnd('\', '/')
}

function IsWithin([string]$Path, [string]$Parent) {
    return $Path.Equals($Parent, [StringComparison]::OrdinalIgnoreCase) -or
        $Path.StartsWith($Parent + '\', [StringComparison]::OrdinalIgnoreCase)
}

function RejectLinks([string]$Path) {
    $Current = $Path
    while ($Current) {
        if (Test-Path -LiteralPath $Current) {
            $Item = Get-Item -LiteralPath $Current -Force
            if ($Item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
                throw "Symbolic links and junctions are not supported: $Current"
            }
        }
        $Parent = [IO.Directory]::GetParent($Current)
        if ($null -eq $Parent) { break }
        $Current = $Parent.FullName
    }
}

function Sha256([string]$Path) {
    $Stream = [IO.File]::OpenRead($Path)
    $Hasher = [Security.Cryptography.SHA256]::Create()
    try {
        return [BitConverter]::ToString($Hasher.ComputeHash($Stream)).Replace('-', '').ToLowerInvariant()
    } finally {
        $Hasher.Dispose()
        $Stream.Dispose()
    }
}

function ReadJson([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) {
        throw "Missing Meson metadata: $Path. Configure and build the directory first."
    }
    $Value = Get-Content -LiteralPath $Path -Raw -Encoding UTF8 | ConvertFrom-Json
    return $Value
}

if ($env:OS -ne 'Windows_NT') {
    throw 'This collector currently supports Windows builds only.'
}

$Project = FullPath (Join-Path $PSScriptRoot '..')
$MarkerName = '.feather-dist.json'
function Test-OwnedOutput([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    RejectLinks $Path
    if (-not (Test-Path -LiteralPath $Path -PathType Container)) {
        throw "Output is not a directory: $Path"
    }
    $Marker = Join-Path $Path $MarkerName
    if (-not (Test-Path -LiteralPath $Marker -PathType Leaf)) {
        throw "Refusing to replace an unowned output directory: $Path"
    }
    RejectLinks $Marker
    $Previous = ReadJson $Marker
    if ($Previous.Collector -ne 'ProjectFeather/collect-dist' -or $Previous.Format -ne 1) {
        throw "Output has no recognized collector manifest: $Path"
    }
    return $true
}

function Publish-Stage([string]$Stage, [string]$Output) {
    if (Test-OwnedOutput $Output) {
        $ResolvedOutput = (Resolve-Path -LiteralPath $Output).ProviderPath
        if ($ResolvedOutput -ne $Output) {
            throw "Output resolved to an unexpected directory: $ResolvedOutput"
        }
        [IO.Directory]::Delete($ResolvedOutput, $true)
    }
    [IO.Directory]::Move($Stage, $Output)
}

function Collect-Build([string]$Build, [string]$Output, [bool]$UseVariantDirectory, [string]$ExpectedVariant) {
    $InfoDirectory = Join-Path $Build 'meson-info'
    $Info = ReadJson (Join-Path $InfoDirectory 'meson-info.json')
    if ($Info.error -or (FullPath $Info.directories.source) -ne $Project -or
        (FullPath $Info.directories.build) -ne $Build) {
        throw 'Meson metadata does not describe this project and build directory.'
    }
    $Machines = ReadJson (Join-Path $InfoDirectory 'intro-machines.json')
    if ($Machines.host.system -ne 'windows') {
        throw 'The selected Meson build is not a Windows build.'
    }

    $Targets = @(ReadJson (Join-Path $InfoDirectory 'intro-targets.json'))
    $Options = @{}
    foreach ($Option in (ReadJson (Join-Path $InfoDirectory 'intro-buildoptions.json'))) {
        $Options[$Option.name] = $Option.value
    }
    foreach ($Name in @('build_cli', 'compiler', 'debugger', 'build_modules')) {
        if (-not $Options.ContainsKey($Name)) { throw "Missing Meson option: $Name" }
    }

    if (-not $Options['build_cli']) { throw 'For a library-only SDK use meson install -C <build>.' }
    $Pgo = $Options['msvc_pgo']
    if ($Pgo -eq 'generate') { throw "Cannot collect a PGO training build: $Build" }
    $Variant = $Options['buildtype']
    if ($UseVariantDirectory -and $Variant -notin 'release', 'debug') {
        throw "Expected a Release or Debug build in $Build. For a custom package, specify -OutputDirectory as well."
    }
    if ($ExpectedVariant -and $Variant -ne $ExpectedVariant) {
        throw "Expected a $ExpectedVariant build in $Build. Check its Meson configuration."
    }
    if ($UseVariantDirectory) { $Output = Join-Path $Output $Variant }

    $Executables = @('feathervm')
    if ($Options['aot'] -eq 'enabled' -and $Options.ContainsKey('build_vm_aot') -and $Options['build_vm_aot']) {
        $Executables += 'feathervm-aot'
    }
    if ($Options['compiler']) { $Executables += 'feather', 'featherc' }
    if ($Options['debugger']) { $Executables += 'featherdbg' }
    $Modules = @()
    if ($Options['build_modules']) {
        $Modules = @($Targets | Where-Object { $_.type -eq 'shared module' -and $_.installed -and
            -not $_.subproject -and $_.name -like '*.felib' } | ForEach-Object { $_.name })
    }

    $Files = @()
    $Libraries = @()
    if ($Options['default_library'] -ne 'static') {
        $Libraries += 'libfeather'
        if ($Options['interpreter']) { $Libraries += 'feather_codegen' }
        if ($Options['compiler']) { $Libraries += 'feather_compiler' }
        if ($Options['debugger']) { $Libraries += 'feather_debug' }
    }
    $Plugins = @()
    if ($Options['aot'] -eq 'enabled' -and $Options['compiler']) { $Plugins += 'feather_llvm' }
    foreach ($Name in ($Executables + $Modules + $Libraries + $Plugins)) {
        $Candidates = @($Targets | Where-Object {
            $_.name -eq $Name -and $_.type -ne 'static library' -and $_.installed -and -not $_.subproject
        })
        if ($Candidates.Count -ne 1) { throw "Missing or ambiguous installed product target: $Name" }

        $Target = $Candidates[0]
        $IsModule = $Modules -contains $Name
        $IsPlugin = $Plugins -contains $Name
        $IsDll = $IsModule -or $IsPlugin -or $Libraries -contains $Name
        $ExpectedType = if ($Libraries -contains $Name) { 'shared library' } elseif ($IsDll) { 'shared module' } else { 'executable' }
        $Extension = if ($IsDll) { '.dll' } else { '.exe' }
        if ($Target.type -ne $ExpectedType -or @($Target.filename).Count -ne 1) {
            throw "Unexpected product target layout: $Name"
        }

        $Source = FullPath $Target.filename[0]
        RejectLinks $Source
        if (-not (IsWithin $Source $Build) -or
            [IO.Path]::GetExtension($Source) -ne $Extension -or
            -not (Test-Path -LiteralPath $Source -PathType Leaf)) {
            throw "Missing or invalid built product: $Name ($Source). Build it before collecting."
        }

        $Relative = [IO.Path]::GetFileName($Source)
        if ($IsModule) { $Relative = 'modules/' + $Relative }
        $Files += [pscustomobject]@{
            Source = $Source
            Path = $Relative
            Sha256 = (Sha256 $Source)
        }
    }

    if ($Modules -contains 'audio.felib' -or $Modules -contains 'window.felib') {
        $Candidates = @($Targets | Where-Object {
            $_.type -eq 'custom' -and $_.installed -and -not $_.subproject -and
            $_.name -match '^SDL3([-_]shared)?\.dll$'
        })
        if ($Candidates.Count -ne 1 -or @($Candidates[0].filename).Count -ne 1) {
            throw 'Missing or ambiguous shared SDL3 runtime target.'
        }
        $Source = FullPath $Candidates[0].filename[0]
        RejectLinks $Source
        if (-not (IsWithin $Source (Join-Path $Build 'modules')) -or
            -not (Test-Path -LiteralPath $Source -PathType Leaf)) {
            throw "Missing or invalid SDL3 runtime: $Source. Build it before collecting."
        }
        $Files += [pscustomobject]@{
            Source = $Source
            Path = 'modules/' + [IO.Path]::GetFileName($Source)
            Sha256 = (Sha256 $Source)
        }
    }

    if ($Options['build_modules'] -and $Options['compiler']) {
        foreach ($Module in $Modules) {
            $Relative = 'modules/' + [IO.Path]::GetFileNameWithoutExtension($Module) + '.fdecl'
            $Source = Join-Path $Build $Relative
            $Target = @($Targets | Where-Object {
                $_.type -eq 'custom' -and $_.installed -and @($_.filename).Count -eq 1 -and
                    (FullPath $_.filename[0]) -eq (FullPath $Source)
            })
            if ($Target.Count -ne 1) { throw "Missing or ambiguous declaration target: $Relative" }
            RejectLinks $Source
            $Files += [pscustomobject]@{ Source = $Source; Path = $Relative; Sha256 = (Sha256 $Source) }
        }
    }
    if ($Options['build_modules']) {
        $Extensions = if ($Options['compiler']) { '.fe', '.fbc' } else { '.fe' }
        foreach ($Script in (Get-ChildItem -LiteralPath (Join-Path $Project 'script_modules') -Filter '*.fe' -File)) {
            foreach ($Extension in $Extensions) {
                $Relative = 'modules/' + $Script.BaseName + $Extension
                $Source = Join-Path $Build $Relative
                RejectLinks $Source
                if (-not (Test-Path -LiteralPath $Source -PathType Leaf)) {
                    throw "Missing built script module: $Source. Build it before collecting."
                }
                $Files += [pscustomobject]@{ Source = $Source; Path = $Relative; Sha256 = (Sha256 $Source) }
            }
        }
    }
    $Syntaxes = @()
    if ($Options['compiler'] -and $Options.ContainsKey('custom_syntax') -and $Options['custom_syntax']) {
        $SyntaxRoot = Join-Path $Project 'syntaxes'
        if (Test-Path -LiteralPath $SyntaxRoot -PathType Container) {
            foreach ($Syntax in (Get-ChildItem -LiteralPath $SyntaxRoot -Filter '*.fgrammar' -File | Sort-Object Name)) {
                $Relative = 'syntaxes/' + $Syntax.Name
                $Source = Join-Path $Build $Relative
                RejectLinks $Source
                if (-not (Test-Path -LiteralPath $Source -PathType Leaf)) {
                    throw "Missing built syntax config: $Source. Reconfigure and build before collecting."
                }
                $Syntaxes += $Relative
                $Files += [pscustomobject]@{ Source = $Source; Path = $Relative; Sha256 = (Sha256 $Source) }
            }
        }
    }
    $Source = Join-Path $Build 'license.txt'
    RejectLinks $Source
    if (-not (Test-Path -LiteralPath $Source -PathType Leaf)) {
        throw "Missing built license.txt in $Build. Reconfigure the build before collecting."
    }
    $Files += [pscustomobject]@{ Source = $Source; Path = 'license.txt'; Sha256 = (Sha256 $Source) }

    [void](Test-OwnedOutput $Output)

    $Parent = [IO.Directory]::GetParent($Output).FullName
    $Leaf = [IO.Path]::GetFileName($Output)
    $Stage = Join-Path $Parent ('.' + $Leaf + '-stage-' + [guid]::NewGuid().ToString('N'))
    try {
        New-Item -ItemType Directory -Path $Stage -Force | Out-Null
        if ($Modules.Count) { New-Item -ItemType Directory -Path (Join-Path $Stage 'modules') | Out-Null }
        if ($Syntaxes.Count) { New-Item -ItemType Directory -Path (Join-Path $Stage 'syntaxes') | Out-Null }
        foreach ($File in $Files) {
            $Destination = Join-Path $Stage $File.Path
            Copy-Item -LiteralPath $File.Source -Destination $Destination
            if ((Sha256 $Destination) -ne $File.Sha256) {
                throw "Product changed during collection: $($File.Source). Retry after the build finishes."
            }
        }

        $Manifest = [ordered]@{
            Collector = 'ProjectFeather/collect-dist'
            Format = 1
            Files = @($Files | Select-Object Path, Sha256)
        }
        $Json = $Manifest | ConvertTo-Json -Depth 4
        [IO.File]::WriteAllText((Join-Path $Stage $MarkerName), $Json, [Text.UTF8Encoding]::new($false))

        Publish-Stage $Stage $Output
    } catch {
        throw "Collection failed: $($_.Exception.Message) Staging, if present: $Stage"
    }

    Write-Host "Collected $($Files.Count) products to $Output (no build performed)."
}

$Output = FullPath $OutputDirectory
$ExplicitBuild = $PSBoundParameters.ContainsKey('BuildDirectory')
$UseVariantDirectory = -not ($ExplicitBuild -and $PSBoundParameters.ContainsKey('OutputDirectory'))
$Builds = [ordered]@{}
if ($ExplicitBuild) {
    $Builds[''] = FullPath $BuildDirectory
} else {
    foreach ($Variant in @('release', 'debug')) {
        $Build = Join-Path $Project "build/$Variant"
        if (Test-Path -LiteralPath $Build) { $Builds[$Variant] = $Build }
    }
    if ($Builds.Count -eq 0) { throw 'No builds found. Run scripts\build.ps1 first.' }
}

foreach ($Build in $Builds.Values) {
    RejectLinks $Build
    RejectLinks $Output
    if ((IsWithin $Project $Output) -or
        (IsWithin $Build $Output) -or (IsWithin $Output $Build) -or
        (IsWithin $Output (Join-Path $Project 'build'))) {
        throw 'Output must not be the project root, a parent of the project/build, or inside a build directory.'
    }
}

# Replace a legacy flat distribution only after staging the new packages.
$Destination = $Output
if ($UseVariantDirectory -and (Test-Path -LiteralPath (Join-Path $Output $MarkerName))) {
    [void](Test-OwnedOutput $Output)
    $Destination = Join-Path (Split-Path $Output) ('.feather-dist-stage-' + [guid]::NewGuid().ToString('N'))
}
foreach ($Entry in $Builds.GetEnumerator()) {
    Collect-Build $Entry.Value $Destination $UseVariantDirectory $Entry.Key
}
if ($Destination -ne $Output) {
    Publish-Stage $Destination $Output
    Write-Host "Migrated distribution to $Output."
}
