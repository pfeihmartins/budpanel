<#
.SYNOPSIS
  Gera app.ico, o ícone do budpanel: dois fones intra-auriculares no amarelo do painel
  (#FFC20E), desenhados em vetor (sem arte de terceiros), em 16 a 256 px.
#>
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
$sizes = 16, 20, 24, 32, 40, 48, 64, 128, 256
$yellow = [Drawing.Color]::FromArgb(255, 0xFF, 0xC2, 0x0E)
$dark = [Drawing.Color]::FromArgb(255, 0x1B, 0x1B, 0x1B)

function Bud([Drawing.Graphics]$g, [float]$ox, [float]$oy, [float]$s, [bool]$mirror) {
    # one earbud on a 100-unit grid (head with the ear tip on the left, long stem); the right
    # bud is the same drawing mirrored
    $state = $g.Save()
    $g.TranslateTransform($ox, $oy)
    if ($mirror) { $g.TranslateTransform(100 * $s, 0); $g.ScaleTransform(-$s, $s) } else { $g.ScaleTransform($s, $s) }
    $b = New-Object Drawing.SolidBrush $yellow
    $g.FillEllipse($b, 14, 4, 58, 50)                     # head
    $g.FillEllipse($b, 2, 20, 28, 30)                     # ear tip
    $path = New-Object Drawing.Drawing2D.GraphicsPath     # stem
    $path.AddArc(46, 30, 22, 22, 180, 180)
    $path.AddLine(68, 41, 68, 88)
    $path.AddArc(46, 77, 22, 22, 0, 180)
    $path.CloseFigure()
    $g.FillPath($b, $path)
    if ($s * 100 -ge 40) {                                # glossy strip
        $hl = New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(120, $dark))
        $g.FillRectangle($hl, 55, 46, 4, 40)
    }
    $g.Restore($state)
}
$pngs = New-Object 'System.Collections.Generic.List[byte[]]'
foreach ($n in $sizes) {
    $bmp = New-Object Drawing.Bitmap $n, $n
    $g = [Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = 'AntiAlias'
    $g.Clear([Drawing.Color]::Transparent)
    # two buds, the right one mirrored and a little higher, filling the square
    $s = $n / 100.0 * 0.56
    Bud $g (0.0 * $n) (0.44 * $n - 0.0) $s $false    # left bud, lower
    Bud $g (0.44 * $n) (0.0 * $n) $s $true           # right bud, higher
    if ($n -ge 256) {   # PNG for the big one, 32-bit DIB for the rest (what every loader reads)
        $ms = New-Object IO.MemoryStream
        $bmp.Save($ms, [Drawing.Imaging.ImageFormat]::Png)
        $pngs.Add($ms.ToArray())
    } else {
        $data = $bmp.LockBits((New-Object Drawing.Rectangle 0, 0, $n, $n), 'ReadOnly', 'Format32bppArgb')
        $px = New-Object byte[] ($n * $n * 4)
        [Runtime.InteropServices.Marshal]::Copy($data.Scan0, $px, 0, $px.Length)
        $bmp.UnlockBits($data)
        $maskRow = [int]([Math]::Ceiling($n / 32.0) * 4)
        $ms = New-Object IO.MemoryStream
        $bw = New-Object IO.BinaryWriter $ms
        $bw.Write([uint32]40); $bw.Write([int32]$n); $bw.Write([int32](2 * $n)); $bw.Write([uint16]1); $bw.Write([uint16]32)
        $bw.Write([uint32]0); $bw.Write([uint32]($n * $n * 4 + $maskRow * $n)); $bw.Write([int32]0); $bw.Write([int32]0)
        $bw.Write([uint32]0); $bw.Write([uint32]0)
        for ($row = $n - 1; $row -ge 0; $row--) { $bw.Write($px, $row * $n * 4, $n * 4) }   # bottom-up BGRA
        $bw.Write((New-Object byte[] ($maskRow * $n)))                                     # AND mask: all opaque-by-alpha
        $bw.Flush()
        $pngs.Add($ms.ToArray())
    }
    $g.Dispose(); $bmp.Dispose()
}

# ICO container with PNG images
$out = Join-Path $PSScriptRoot 'app.ico'
$fs = [IO.File]::Create($out)
$w = New-Object IO.BinaryWriter $fs
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
    $n = $sizes[$i]
    $w.Write([byte]($(if ($n -ge 256) { 0 } else { $n }))); $w.Write([byte]($(if ($n -ge 256) { 0 } else { $n })))
    $w.Write([byte]0); $w.Write([byte]0); $w.Write([uint16]1); $w.Write([uint16]32)
    $w.Write([uint32]$pngs[$i].Length); $w.Write([uint32]$offset)
    $offset += $pngs[$i].Length
}
foreach ($p in $pngs) { $w.Write($p) }
$w.Close()
"app.ico: $($sizes -join ', ') px"
