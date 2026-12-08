# Writes the Link application icon (.ico: 16, 20, 24, 32, 40, 48, 64, 128 and 256 px) from the logo
# artwork assets\link-logo.png, cut to a rounded-square tile. Used for Link.exe
# (app.rc) and the installer (SetupIconFile).
# Usage: .\tools\Make-AppIcon.ps1 -OutFile build\gen\app.ico [-PreviewPng preview.png] [-Source logo.png]
param([Parameter(Mandatory)][string]$OutFile, [string]$PreviewPng,
      [string]$Source = (Join-Path (Split-Path -Parent $PSScriptRoot) 'assets\link-logo.png'))
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing

$logo = [System.Drawing.Image]::FromFile((Resolve-Path $Source))
if ($logo.Width -ne $logo.Height) { throw "Logo must be square: $Source is $($logo.Width)x$($logo.Height)" }

function Resize-Image([System.Drawing.Image]$image, [int]$size) {
    $bitmap = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bitmap)
    $g.InterpolationMode = 'HighQualityBicubic'
    $g.PixelOffsetMode = 'HighQuality'
    $g.CompositingQuality = 'HighQuality'
    $g.SmoothingMode = 'AntiAlias'
    $attributes = New-Object System.Drawing.Imaging.ImageAttributes
    $attributes.SetWrapMode([System.Drawing.Drawing2D.WrapMode]::TileFlipXY) # no dark fringe at the edges
    $g.DrawImage($image, (New-Object System.Drawing.Rectangle 0, 0, $size, $size), 0, 0, $image.Width, $image.Height, 'Pixel', $attributes)
    $attributes.Dispose(); $g.Dispose()
    return $bitmap
}

# Downscale in steps of at most 2x so thin strokes stay smooth at 16-48 px.
function New-IconFrame([int]$size) {
    $current = $logo
    $owned = $false
    while ($current.Width -gt 2 * $size) {
        $next = Resize-Image $current ([int][Math]::Ceiling($current.Width / 2))
        if ($owned) { $current.Dispose() }
        $current = $next; $owned = $true
    }
    $frame = Resize-Image $current $size
    if ($owned) { $current.Dispose() }
    Set-RoundedTile $frame
    return $frame
}

# Silhouette: a rounded square inset 8/256 with corner radius 52/256, transparent
# outside. Only the tile's alpha changes; the logo's pixels (and the white symbol) are left as they are.
function Set-RoundedTile([System.Drawing.Bitmap]$bitmap) {
    $size = $bitmap.Width
    $s = $size / 256.0
    $inset = [Math]::Max(0.5, 8 * $s); $extent = $size - 2 * $inset; $d = 2 * 52 * $s
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $path.AddArc($inset, $inset, $d, $d, 180, 90)
    $path.AddArc($inset + $extent - $d, $inset, $d, $d, 270, 90)
    $path.AddArc($inset + $extent - $d, $inset + $extent - $d, $d, $d, 0, 90)
    $path.AddArc($inset, $inset + $extent - $d, $d, $d, 90, 90)
    $path.CloseFigure()
    $mask = New-Object System.Drawing.Bitmap $size, $size, ([System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($mask)
    $g.SmoothingMode = 'AntiAlias'; $g.PixelOffsetMode = 'HighQuality'
    $g.Clear([System.Drawing.Color]::Transparent)
    $g.FillPath([System.Drawing.Brushes]::White, $path)
    $g.Dispose(); $path.Dispose()

    $rect = New-Object System.Drawing.Rectangle 0, 0, $size, $size
    $format = [System.Drawing.Imaging.PixelFormat]::Format32bppArgb
    $count = $size * $size * 4
    $pixels = New-Object byte[] $count; $alpha = New-Object byte[] $count
    $data = $bitmap.LockBits($rect, 'ReadWrite', $format); [Runtime.InteropServices.Marshal]::Copy($data.Scan0, $pixels, 0, $count)
    $maskData = $mask.LockBits($rect, 'ReadOnly', $format); [Runtime.InteropServices.Marshal]::Copy($maskData.Scan0, $alpha, 0, $count)
    for ($i = 3; $i -lt $count; $i += 4) { $pixels[$i] = [byte]([int]$pixels[$i] * [int]$alpha[$i] / 255) } # BGRA: alpha only
    [Runtime.InteropServices.Marshal]::Copy($pixels, 0, $data.Scan0, $count)
    $bitmap.UnlockBits($data); $mask.UnlockBits($maskData); $mask.Dispose()
}
# Classic 32-bit DIB frame (BITMAPINFOHEADER, bottom-up BGRA, empty AND mask): readable by every icon consumer.
function ConvertTo-DibFrame([System.Drawing.Bitmap]$bitmap) {
    $size = $bitmap.Width
    $stream = New-Object System.IO.MemoryStream
    $w = New-Object System.IO.BinaryWriter $stream
    $w.Write([UInt32]40); $w.Write([Int32]$size); $w.Write([Int32]($size * 2)); $w.Write([UInt16]1); $w.Write([UInt16]32)
    $w.Write([UInt32]0); $w.Write([UInt32]0); $w.Write([Int32]0); $w.Write([Int32]0); $w.Write([UInt32]0); $w.Write([UInt32]0)
    for ($y = $size - 1; $y -ge 0; $y--) {
        for ($x = 0; $x -lt $size; $x++) {
            $c = $bitmap.GetPixel($x, $y)
            $w.Write([byte]$c.B); $w.Write([byte]$c.G); $w.Write([byte]$c.R); $w.Write([byte]$c.A)
        }
    }
    $maskRow = [int]([Math]::Ceiling($size / 32.0) * 4)
    $w.Write((New-Object byte[] ($maskRow * $size)))
    $w.Flush()
    return $stream.ToArray()
}

$sizes = 16, 20, 24, 32, 40, 48, 64, 128, 256
$frames = foreach ($size in $sizes) {
    $bitmap = New-IconFrame $size
    if ($size -ge 256) {
        $stream = New-Object System.IO.MemoryStream
        $bitmap.Save($stream, [System.Drawing.Imaging.ImageFormat]::Png)
        $data = $stream.ToArray()
    } else {
        $data = ConvertTo-DibFrame $bitmap
    }
    if ($PreviewPng -and $size -eq 256) { $bitmap.Save($PreviewPng, [System.Drawing.Imaging.ImageFormat]::Png) }
    $bitmap.Dispose()
    , @($size, $data)
}

# ICONDIR + ICONDIRENTRY[] + frame payloads.
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $OutFile) | Out-Null
$out = New-Object System.IO.MemoryStream
$writer = New-Object System.IO.BinaryWriter $out
$writer.Write([UInt16]0); $writer.Write([UInt16]1); $writer.Write([UInt16]$frames.Count)
$offset = 6 + 16 * $frames.Count
foreach ($frame in $frames) {
    $size = $frame[0]; $data = $frame[1]
    $writer.Write([byte]($size % 256)); $writer.Write([byte]($size % 256))
    $writer.Write([byte]0); $writer.Write([byte]0)
    $writer.Write([UInt16]1); $writer.Write([UInt16]32)
    $writer.Write([UInt32]$data.Length); $writer.Write([UInt32]$offset)
    $offset += $data.Length
}
foreach ($frame in $frames) { $writer.Write([byte[]]$frame[1]) }
$writer.Flush()
[System.IO.File]::WriteAllBytes((Join-Path (Resolve-Path (Split-Path -Parent $OutFile)) (Split-Path -Leaf $OutFile)), $out.ToArray())
$writer.Dispose()
$logo.Dispose()
