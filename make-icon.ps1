Add-Type -AssemblyName System.Drawing
$images = foreach ($s in 16,24,32,48,64,256) {
  $b = New-Object Drawing.Bitmap $s,$s
  $g = [Drawing.Graphics]::FromImage($b); $g.SmoothingMode='AntiAlias'; $g.ScaleTransform($s/64,$s/64)
  $dark = New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(255,24,28,38))
  $green = New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(255,46,204,113))
  $p = New-Object Drawing.Drawing2D.GraphicsPath
  $x=3;$y=8;$w=58;$h=40;$d=14
  $p.AddArc($x,$y,$d,$d,180,90);$p.AddArc($x+$w-$d,$y,$d,$d,270,90);$p.AddArc($x+$w-$d,$y+$h-$d,$d,$d,0,90);$p.AddArc($x,$y+$h-$d,$d,$d,90,90);$p.CloseFigure()
  $g.FillPath($dark,$p)
  $g.DrawPath((New-Object Drawing.Pen ([Drawing.Color]::FromArgb(255,46,204,113)),3),$p)
  $g.FillPolygon($green,[Drawing.PointF[]]@((New-Object Drawing.PointF 25,18),(New-Object Drawing.PointF 25,38),(New-Object Drawing.PointF 43,28)))
  $g.FillRectangle($green,20,53,24,4)
  $m = New-Object IO.MemoryStream; $b.Save($m,'Png'); ,@($s,$m.ToArray())
}
$o = New-Object IO.MemoryStream; $w = New-Object IO.BinaryWriter $o
$w.Write([uint16]0);$w.Write([uint16]1);$w.Write([uint16]$images.Count); $off = 6+16*$images.Count
foreach($i in $images){ $n=[byte]($i[0] % 256); $w.Write($n);$w.Write($n);$w.Write([uint16]0);$w.Write([uint16]1);$w.Write([uint16]32);$w.Write([uint32]$i[1].Length);$w.Write([uint32]$off); $off+=$i[1].Length }
foreach($i in $images){ $w.Write([byte[]]$i[1]) }
[IO.File]::WriteAllBytes("$PSScriptRoot\app.ico",$o.ToArray())
