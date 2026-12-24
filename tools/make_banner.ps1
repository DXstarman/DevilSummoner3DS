param($out,$see)
# Original HOME Menu banner: a summoning circle and the app's name. Drawn from shapes and a Windows font; nothing from the game.
Add-Type -AssemblyName System.Drawing
$k=4; $b=New-Object Drawing.Bitmap (256*$k),(128*$k),([Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g=[Drawing.Graphics]::FromImage($b); $g.SmoothingMode='AntiAlias'; $g.PixelOffsetMode='HighQuality'; $g.ScaleTransform($k,$k)
function Col($a,$r,$gg,$bb){[Drawing.Color]::FromArgb($a,$r,$gg,$bb)}
function Pen2($c,$w){$p=New-Object Drawing.Pen $c,$w; $p.LineJoin='Round'; $p}
$cx=128; $cy=64; $R=60
$path=New-Object Drawing.Drawing2D.GraphicsPath; $path.AddEllipse($cx-$R,$cy-$R,2*$R,2*$R)
$br=New-Object Drawing.Drawing2D.PathGradientBrush $path; $br.CenterColor=(Col 255 120 24 44); $br.SurroundColors=@((Col 255 26 10 44)); $g.FillPath($br,$path)
$gold=Col 255 226 178 70
$g.DrawEllipse((Pen2 $gold 2.4),$cx-58.5,$cy-58.5,117,117); $g.DrawEllipse((Pen2 $gold 1.2),$cx-47,$cy-47,94,94)
for($i=0;$i -lt 24;$i++){ $a=$i*[Math]::PI/12; $r1=49.5; $r2=if($i%2){53}else{56}; $g.DrawLine((Pen2 $gold 1.6),[single]($cx+$r1*[Math]::Cos($a)),[single]($cy+$r1*[Math]::Sin($a)),[single]($cx+$r2*[Math]::Cos($a)),[single]($cy+$r2*[Math]::Sin($a))) }
$pts=0..6 | % { $a=-[Math]::PI/2+$_*3*2*[Math]::PI/7; New-Object Drawing.PointF ([single]($cx+46*[Math]::Cos($a))),([single]($cy+46*[Math]::Sin($a))) }
$g.DrawPolygon((Pen2 (Col 255 226 178 70) 1.5),[Drawing.PointF[]]$pts)
function Word($t,$size,$y,$c1,$c2,$edge,$w){
 $p=New-Object Drawing.Drawing2D.GraphicsPath; $ff=New-Object Drawing.FontFamily 'Georgia'
 $p.AddString($t,$ff,1,$size,(New-Object Drawing.PointF 0,0),[Drawing.StringFormat]::GenericTypographic); $q=$p.GetBounds()
 $m=New-Object Drawing.Drawing2D.Matrix; $sx=[Math]::Min(1.0,(244.0/$q.Width)); $m.Translate([single](128-$sx*($q.X+$q.Width/2)),[single]($y-$q.Y)); $m.Scale([single]$sx,[single]1); $p.Transform($m); $q=$p.GetBounds()
 $g.DrawPath((Pen2 $edge $w),$p); $q.Inflate(1,1); $lb=New-Object Drawing.Drawing2D.LinearGradientBrush $q,$c1,$c2,90; $g.FillPath($lb,$p) }
$dark=Col 255 18 8 40
Word 'DEVIL SUMMONER' 36 41 (Col 255 150 110 255) (Col 255 255 255 255) $dark 6
Word 'UNOFFICIAL FAN ENGINE' 12.5 80 (Col 255 255 214 120) (Col 255 255 160 60) $dark 4.5
$g.Dispose()
$s=New-Object Drawing.Bitmap 256,128,([Drawing.Imaging.PixelFormat]::Format32bppArgb); $h=[Drawing.Graphics]::FromImage($s); $h.InterpolationMode='HighQualityBicubic'; $h.PixelOffsetMode='HighQuality'; $h.CompositingMode='SourceCopy'; $h.DrawImage($b,(New-Object Drawing.Rectangle 0,0,256,128)); $h.Dispose(); $s.Save($out)
$v=New-Object Drawing.Bitmap 768,768; $h=[Drawing.Graphics]::FromImage($v); $h.InterpolationMode='NearestNeighbor'; $h.PixelOffsetMode='Half'; $h.Clear((Col 255 235 238 242)); $h.FillRectangle((New-Object Drawing.SolidBrush (Col 255 70 90 110)),0,384,768,384); $h.DrawImage($s,0,0,768,384); $h.DrawImage($s,0,384,768,384); $h.Dispose(); $v.Save($see)
