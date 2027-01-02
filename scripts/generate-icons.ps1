[CmdletBinding()]
param(
    [string]$AssetsDirectory
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

if ([string]::IsNullOrWhiteSpace($AssetsDirectory)) {
    $AssetsDirectory = Join-Path (Split-Path -Parent $PSScriptRoot) 'assets'
}

Add-Type -AssemblyName System.Drawing

function New-ResizedBitmap {
    param(
        [Parameter(Mandatory)][System.Drawing.Image]$Source,
        [Parameter(Mandatory)][int]$Size
    )

    $Bitmap = New-Object System.Drawing.Bitmap($Size, $Size, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $Graphics = [System.Drawing.Graphics]::FromImage($Bitmap)
    try {
        $Graphics.Clear([System.Drawing.Color]::Transparent)
        $Graphics.CompositingMode = [System.Drawing.Drawing2D.CompositingMode]::SourceCopy
        $Graphics.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
        $Graphics.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $Graphics.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
        $Graphics.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality

        $WrapMode = New-Object System.Drawing.Imaging.ImageAttributes
        try {
            $WrapMode.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY)
            $DestRect = New-Object System.Drawing.Rectangle(0, 0, $Size, $Size)
            $Graphics.DrawImage($Source, $DestRect, 0, 0, $Source.Width, $Source.Height, [System.Drawing.GraphicsUnit]::Pixel, $WrapMode)
        } finally {
            $WrapMode.Dispose()
        }
    } finally {
        $Graphics.Dispose()
    }
    return $Bitmap
}

function Convert-BitmapToPngBytes {
    param([Parameter(Mandatory)][System.Drawing.Bitmap]$Bitmap)

    $Stream = New-Object System.IO.MemoryStream
    try {
        $Bitmap.Save($Stream, [System.Drawing.Imaging.ImageFormat]::Png)
        return , $Stream.ToArray()
    } finally {
        $Stream.Dispose()
    }
}

function Convert-BitmapToDibBytes {
    param([Parameter(Mandatory)][System.Drawing.Bitmap]$Bitmap)

    $Width = $Bitmap.Width
    $Height = $Bitmap.Height
    $Rect = New-Object System.Drawing.Rectangle(0, 0, $Width, $Height)
    $Data = $Bitmap.LockBits($Rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    try {
        $Stride = $Data.Stride
        $PixelBytes = New-Object byte[] ($Stride * $Height)
        [System.Runtime.InteropServices.Marshal]::Copy($Data.Scan0, $PixelBytes, 0, $PixelBytes.Length)
    } finally {
        $Bitmap.UnlockBits($Data)
    }

    $MaskRowStride = [int]([Math]::Floor(($Width + 31) / 32) * 4)
    $XorSize = $Width * $Height * 4
    $AndSize = $MaskRowStride * $Height

    $Stream = New-Object System.IO.MemoryStream
    $Writer = New-Object System.IO.BinaryWriter($Stream)
    try {
        # BITMAPINFOHEADER (40 bytes)
        $Writer.Write([uint32]40)                 # biSize
        $Writer.Write([int32]$Width)              # biWidth
        $Writer.Write([int32]($Height * 2))       # biHeight (XOR + AND)
        $Writer.Write([uint16]1)                  # biPlanes
        $Writer.Write([uint16]32)                 # biBitCount
        $Writer.Write([uint32]0)                  # biCompression (BI_RGB)
        $Writer.Write([uint32]($XorSize + $AndSize)) # biSizeImage
        $Writer.Write([int32]0)                   # biXPelsPerMeter
        $Writer.Write([int32]0)                   # biYPelsPerMeter
        $Writer.Write([uint32]0)                  # biClrUsed
        $Writer.Write([uint32]0)                  # biClrImportant

        # XOR bitmap (bottom-up 32bpp BGRA)
        $RowBuffer = New-Object byte[] ($Width * 4)
        for ($y = $Height - 1; $y -ge 0; $y--) {
            [Array]::Copy($PixelBytes, $y * $Stride, $RowBuffer, 0, $RowBuffer.Length)
            $Writer.Write($RowBuffer)
        }

        # AND mask (bottom-up 1bpp: 1 where alpha == 0)
        $MaskRow = New-Object byte[] $MaskRowStride
        for ($y = $Height - 1; $y -ge 0; $y--) {
            [Array]::Clear($MaskRow, 0, $MaskRow.Length)
            $RowOffset = $y * $Stride
            for ($x = 0; $x -lt $Width; $x++) {
                $Alpha = $PixelBytes[$RowOffset + $x * 4 + 3]
                if ($Alpha -eq 0) {
                    $MaskRow[[int][Math]::Floor($x / 8)] = $MaskRow[[int][Math]::Floor($x / 8)] -bor (1 -shl (7 - ($x % 8)))
                }
            }
            $Writer.Write($MaskRow)
        }

        $Writer.Flush()
        return , $Stream.ToArray()
    } finally {
        $Writer.Dispose()
        $Stream.Dispose()
    }
}

function Convert-PngToIco {
    param(
        [Parameter(Mandatory)][string]$InputPath,
        [Parameter(Mandatory)][string]$OutputPath,
        [int[]]$Sizes = @(16, 24, 32, 48, 64, 128, 256)
    )

    if (-not (Test-Path -LiteralPath $InputPath -PathType Leaf)) {
        throw "Missing source icon: $InputPath"
    }

    $Source = [System.Drawing.Image]::FromFile($InputPath)
    try {
        $Entries = New-Object System.Collections.Generic.List[object]
        foreach ($Size in $Sizes) {
            $Bitmap = New-ResizedBitmap -Source $Source -Size $Size
            try {
                # Use uncompressed 32bpp DIB for small sizes and PNG for >= 128px (standard Windows ICO layout).
                if ($Size -ge 128) {
                    $Bytes = Convert-BitmapToPngBytes -Bitmap $Bitmap
                } else {
                    $Bytes = Convert-BitmapToDibBytes -Bitmap $Bitmap
                }
                $Entries.Add([pscustomobject]@{
                    Size  = $Size
                    Bytes = $Bytes
                })
            } finally {
                $Bitmap.Dispose()
            }
        }

        $OutputDir = Split-Path -Parent $OutputPath
        if ($OutputDir -and -not (Test-Path -LiteralPath $OutputDir)) {
            New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null
        }

        $Stream = [System.IO.File]::Create($OutputPath)
        $Writer = New-Object System.IO.BinaryWriter($Stream)
        try {
            # ICONDIR header (6 bytes)
            $Writer.Write([uint16]0)              # idReserved
            $Writer.Write([uint16]1)              # idType (1 = ICO)
            $Writer.Write([uint16]$Entries.Count) # idCount

            $Offset = 6 + (16 * $Entries.Count)
            foreach ($Entry in $Entries) {
                $DimByte = if ($Entry.Size -ge 256) { [byte]0 } else { [byte]$Entry.Size }
                $Writer.Write($DimByte)                   # bWidth
                $Writer.Write($DimByte)                   # bHeight
                $Writer.Write([byte]0)                    # bColorCount
                $Writer.Write([byte]0)                    # bReserved
                $Writer.Write([uint16]1)                  # wPlanes
                $Writer.Write([uint16]32)                 # wBitCount
                $Writer.Write([uint32]$Entry.Bytes.Length) # dwBytesInRes
                $Writer.Write([uint32]$Offset)            # dwImageOffset
                $Offset += $Entry.Bytes.Length
            }

            foreach ($Entry in $Entries) {
                $Writer.Write([byte[]]$Entry.Bytes)
            }
            $Writer.Flush()
        } finally {
            $Writer.Dispose()
            $Stream.Dispose()
        }
    } finally {
        $Source.Dispose()
    }
}

$AssetsRoot = [System.IO.Path]::GetFullPath($AssetsDirectory)
$Icons = @(
    @{ Source = 'feather-logo.png';          Output = 'feather-logo.ico' }
    @{ Source = 'feather-language-logo.png'; Output = 'feather-language-logo.ico' }
)

foreach ($Icon in $Icons) {
    $InputPath = Join-Path $AssetsRoot $Icon.Source
    $OutputPath = Join-Path $AssetsRoot $Icon.Output
    Convert-PngToIco -InputPath $InputPath -OutputPath $OutputPath
    $SizeKB = [Math]::Round((Get-Item -LiteralPath $OutputPath).Length / 1024, 1)
    Write-Host "Generated $OutputPath ($SizeKB KB)"
}
