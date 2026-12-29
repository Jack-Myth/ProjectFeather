param(
    [string]$ExtensionDir = (Join-Path $PSScriptRoot "..\editors\vscode-feather"),
    [string]$OutDir = ""
)

$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$ExtRoot = (Resolve-Path $ExtensionDir).Path
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = $ExtRoot
} else {
    New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
    $OutDir = (Resolve-Path $OutDir).Path
}

$PkgPath = Join-Path $ExtRoot "package.json"
$Pkg = Get-Content $PkgPath -Raw -Encoding UTF8 | ConvertFrom-Json
$Name = $Pkg.name
$Version = $Pkg.version
$Publisher = $Pkg.publisher
$DisplayName = $Pkg.displayName
$Description = $Pkg.description
$Engine = $Pkg.engines.vscode
$Categories = ($Pkg.categories -join ",")
$Icon = $Pkg.icon
$OutFile = Join-Path $OutDir "$Name-$Version.vsix"

# 先运行语法检查
Push-Location $ExtRoot
try {
    & npm run check | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "npm run check failed"
    }
} finally {
    Pop-Location
}

# 若本机已安装全局 vsce，优先使用官方打包器
$Vsce = Get-Command vsce -ErrorAction SilentlyContinue
if ($Vsce) {
    Push-Location $ExtRoot
    try {
        & $Vsce.Source package --out $OutFile | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "vsce package failed"
        }
        Write-Host "Packaged via vsce: $OutFile"
        exit 0
    } finally {
        Pop-Location
    }
}

# 离线零依赖标准 VSIX 打包（严格遵循 VS Code VSIX ZIP 结构）
function Escape-Xml([string]$Text) {
    if ($null -eq $Text) { return "" }
    return [System.Security.SecurityElement]::Escape($Text)
}

$ContentTypesXml = @"
<?xml version="1.0" encoding="utf-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
  <Default Extension=".json" ContentType="application/json"/>
  <Default Extension=".js" ContentType="application/javascript"/>
  <Default Extension=".md" ContentType="text/markdown"/>
  <Default Extension=".png" ContentType="image/png"/>
  <Default Extension=".vsixmanifest" ContentType="text/xml"/>
</Types>
"@

$IconMetadataXml = ""
$IconAssetXml = ""
if (-not [string]::IsNullOrWhiteSpace($Icon)) {
    $IconRel = $Icon.Replace('\', '/').TrimStart('./')
    $IconMetadataXml = "`n    <Icon>extension/$(Escape-Xml $IconRel)</Icon>"
    $IconAssetXml = "`n    <Asset Type=`"Microsoft.VisualStudio.Services.Icons.Default`" Path=`"extension/$(Escape-Xml $IconRel)`" Addressable=`"true`"/>"
}

$ManifestXml = @"
<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011" xmlns:d="http://schemas.microsoft.com/developer/vsx-schema-design/2011">
  <Metadata>
    <Identity Language="en-US" Id="$(Escape-Xml $Name)" Version="$(Escape-Xml $Version)" Publisher="$(Escape-Xml $Publisher)"/>
    <DisplayName>$(Escape-Xml $DisplayName)</DisplayName>
    <Description xml:space="preserve">$(Escape-Xml $Description)</Description>
    <Categories>$(Escape-Xml $Categories)</Categories>$IconMetadataXml
    <Properties>
      <Property Id="Microsoft.VisualStudio.Code.Engine" Value="$(Escape-Xml $Engine)"/>
      <Property Id="Microsoft.VisualStudio.Code.ExtensionDependencies" Value=""/>
      <Property Id="Microsoft.VisualStudio.Code.ExtensionPack" Value=""/>
      <Property Id="Microsoft.VisualStudio.Code.ExtensionKind" Value="workspace"/>
    </Properties>
  </Metadata>
  <Installation>
    <InstallationTarget Id="Microsoft.VisualStudio.Code"/>
  </Installation>
  <Dependencies/>
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true"/>
    <Asset Type="Microsoft.VisualStudio.Services.Content.Details" Path="extension/README.md" Addressable="true"/>$IconAssetXml
  </Assets>
</PackageManifest>
"@

if (Test-Path $OutFile) {
    Remove-Item $OutFile -Force
}

$Utf8NoBom = New-Object System.Text.UTF8Encoding($false)
$Zip = [System.IO.Compression.ZipFile]::Open($OutFile, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    function Add-TextEntry([string]$EntryName, [string]$Content) {
        $Entry = $Zip.CreateEntry($EntryName, [System.IO.Compression.CompressionLevel]::Optimal)
        $Stream = $Entry.Open()
        $Writer = New-Object System.IO.StreamWriter($Stream, $Utf8NoBom)
        $Writer.Write($Content)
        $Writer.Dispose()
    }

    Add-TextEntry "[Content_Types].xml" $ContentTypesXml
    Add-TextEntry "extension.vsixmanifest" $ManifestXml

    $Files = Get-ChildItem -Path $ExtRoot -Recurse -File | Where-Object {
        $Rel = $_.FullName.Substring($ExtRoot.Length + 1).Replace('\', '/')
        if ($Rel -like "test/*" -or $Rel -like ".vscode/*" -or $Rel -like "node_modules/*") { return $false }
        if ($Rel -eq ".gitignore" -or $Rel -eq ".vscodeignore" -or $Rel -like "*.vsix") { return $false }
        return $true
    }

    foreach ($File in $Files) {
        $Rel = $File.FullName.Substring($ExtRoot.Length + 1).Replace('\', '/')
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
            $Zip,
            $File.FullName,
            "extension/$Rel",
            [System.IO.Compression.CompressionLevel]::Optimal
        ) | Out-Null
    }
} finally {
    $Zip.Dispose()
}

Write-Host "Packaged VSIX: $OutFile ($([math]::Round((Get-Item $OutFile).Length / 1KB, 1)) KB)"
