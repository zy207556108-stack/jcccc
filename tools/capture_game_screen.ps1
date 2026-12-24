param(
    [string]$PrintWindowOut = "D:\jcc\build\game_pw.png",
    [string]$ScreenOut = "D:\jcc\build\game_screen.png",
    [switch]$NoFocusSwitch
)

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class WinCap3 {
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT rect);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hWnd, IntPtr hdcBlt, uint nFlags);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr hWnd);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
}
"@

$p = Get-Process -Name jkchess_hd -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $p) { throw "jkchess_hd not running" }
$h = $p.MainWindowHandle
$r = New-Object WinCap3+RECT
[WinCap3]::GetWindowRect($h, [ref]$r) | Out-Null
$w = $r.Right - $r.Left
$hh = $r.Bottom - $r.Top

$bmp1 = New-Object System.Drawing.Bitmap($w, $hh)
$g1 = [System.Drawing.Graphics]::FromImage($bmp1)
$hdc = $g1.GetHdc()
$okPw = [WinCap3]::PrintWindow($h, $hdc, 2)
$g1.ReleaseHdc($hdc)
$g1.Dispose()
$bmp1.Save($PrintWindowOut, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp1.Dispose()

$prevFg = [WinCap3]::GetForegroundWindow()
$switched = $false
if (-not $NoFocusSwitch) {
    if ([WinCap3]::IsIconic($h)) { [WinCap3]::ShowWindow($h, 9) | Out-Null }
    if ($prevFg -ne $h) {
        [WinCap3]::SetForegroundWindow($h) | Out-Null
        $switched = $true
        Start-Sleep -Milliseconds 450
    }
}
$vs = [System.Windows.Forms.SystemInformation]::VirtualScreen
$bmp2 = New-Object System.Drawing.Bitmap($vs.Width, $vs.Height)
$g2 = [System.Drawing.Graphics]::FromImage($bmp2)
$g2.CopyFromScreen($vs.Left, $vs.Top, 0, 0, $bmp2.Size)
$bmp2.Save($ScreenOut, [System.Drawing.Imaging.ImageFormat]::Png)
$g2.Dispose()
$bmp2.Dispose()

if ($switched -and $prevFg -ne [IntPtr]::Zero) {
    [WinCap3]::SetForegroundWindow($prevFg) | Out-Null
}
Write-Host "OK pid=$($p.Id) hwnd=$h rect=$($r.Left),$($r.Top) ${w}x${hh} printWindow=$okPw switched=$switched virtualScreen=$($vs.Width)x$($vs.Height)"
