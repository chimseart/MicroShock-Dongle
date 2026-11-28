# Draws the app's icon: MicroShock's dongle plug-in tile (the rail's "BT" one): a USB dongle, its plug then its body,
# and BT under it, white on the rail's grey, as mapper.slint draws it in a 44 px tile. Writes ui/icon.png (the window's)
# and app.ico (the exe's, 16 to 256 px). Run: powershell -ExecutionPolicy Bypass -File make_icon.ps1
Add-Type -AssemblyName System.Drawing
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

function Draw-Tile([int]$size) {
	$bmp = New-Object Drawing.Bitmap $size, $size, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
	$g = [Drawing.Graphics]::FromImage($bmp)
	$g.SmoothingMode = 'AntiAlias'
	$g.TextRenderingHint = 'AntiAliasGridFit'
	$g.Clear([Drawing.Color]::Transparent)
	$s = $size / 44.0
	function RoundRect([float]$x, [float]$y, [float]$w, [float]$h, [float]$r) {
		$p = New-Object Drawing.Drawing2D.GraphicsPath
		$d = [Math]::Max($r * 2, 0.01)
		$p.AddArc($x, $y, $d, $d, 180, 90); $p.AddArc($x + $w - $d, $y, $d, $d, 270, 90)
		$p.AddArc($x + $w - $d, $y + $h - $d, $d, $d, 0, 90); $p.AddArc($x, $y + $h - $d, $d, $d, 90, 90)
		$p.CloseFigure(); return $p
	}
	# The tile
	$tile = RoundRect 0 0 ($size - 1) ($size - 1) (7 * $s)
	$g.FillPath((New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(255, 0x56, 0x56, 0x53))), $tile)
	$pen = New-Object Drawing.Pen ([Drawing.Color]::White), ([Math]::Max(1.5 * $s, 1.0))
	# The dongle: plug 8 x 6, then body 12 x 14, centred, as in the tile; a little higher to leave room for BT
	$top = (44 - 24) / 2 - 2
	$g.DrawPath($pen, (RoundRect (18 * $s) ($top * $s) (8 * $s) (6 * $s) (1 * $s)))
	$g.DrawPath($pen, (RoundRect (16 * $s) (($top + 5) * $s) (12 * $s) (14 * $s) (3 * $s)))
	# BT under it
	$font = New-Object Drawing.Font 'Consolas', ([float](10 * $s)), ([Drawing.FontStyle]::Bold), ([Drawing.GraphicsUnit]::Pixel)
	$fmt = New-Object Drawing.StringFormat
	$fmt.Alignment = 'Center'
	$g.DrawString('BT', $font, [Drawing.Brushes]::White, (New-Object Drawing.RectangleF 0, ([float](($top + 19.5) * $s)), $size, ([float](14 * $s))), $fmt)
	$g.Dispose()
	return $bmp
}

$big = Draw-Tile 256
$big.Save((Join-Path $here 'ui\icon.png'), [Drawing.Imaging.ImageFormat]::Png)

# The .ico: PNG images inside, one per size (Windows Vista on)
$sizes = 16, 24, 32, 48, 64, 128, 256
$pngs = foreach ($n in $sizes) { $ms = New-Object IO.MemoryStream; (Draw-Tile $n).Save($ms, [Drawing.Imaging.ImageFormat]::Png); , $ms.ToArray() }
$out = New-Object IO.MemoryStream
$w = New-Object IO.BinaryWriter $out
$w.Write([uint16]0); $w.Write([uint16]1); $w.Write([uint16]$sizes.Count)
$offset = 6 + 16 * $sizes.Count
for ($i = 0; $i -lt $sizes.Count; $i++) {
	$n = $sizes[$i]
	$w.Write([byte]($n % 256)); $w.Write([byte]($n % 256)); $w.Write([byte]0); $w.Write([byte]0)
	$w.Write([uint16]1); $w.Write([uint16]32); $w.Write([uint32]$pngs[$i].Length); $w.Write([uint32]$offset)
	$offset += $pngs[$i].Length
}
foreach ($p in $pngs) { $w.Write($p) }
[IO.File]::WriteAllBytes((Join-Path $here 'app.ico'), $out.ToArray())
'wrote ui\icon.png and app.ico'
