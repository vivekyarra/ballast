# Record the control-room wall during one commissioning run on QNX.
#   powershell -ExecutionPolicy Bypass -File host\record_wall.ps1 [-Seconds 135] [-Url http://localhost:8080/wall.html] [-Out media\wall_commissioning.mp4] [-NoRun]
# Needs Chrome and ffmpeg (on PATH, or set $env:FFMPEG). Don't touch the laptop while it records.
param([int]$Seconds = 135, [string]$Url = "http://localhost:8080/wall.html", [string]$Out = "media\wall_commissioning.mp4", [switch]$NoRun)
$ff = if ($env:FFMPEG) { $env:FFMPEG } else { "ffmpeg" }
New-Item -ItemType Directory -Force (Split-Path -Parent $Out) | Out-Null
$chrome = "C:\Program Files\Google\Chrome\Application\chrome.exe"
$prof = Join-Path $env:TEMP "ballast-rec-profile"
$p = Start-Process $chrome -ArgumentList "--user-data-dir=`"$prof`"","--no-first-run","--kiosk","--app=$Url" -PassThru
Start-Sleep 8
if (-not $NoRun) {
  Start-Job { Start-Sleep 3; wsl -e bash -lc "ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -p 2222 root@localhost 'echo start > /dev/ballast/commission'" } | Out-Null
}
& $ff -hide_banner -loglevel error -y -f gdigrab -framerate 30 -draw_mouse 0 -i desktop -t $Seconds -c:v libx264 -preset veryfast -crf 20 -pix_fmt yuv420p $Out
Get-Process chrome -ErrorAction SilentlyContinue | Where-Object { $_.Path -and (Get-CimInstance Win32_Process -Filter "ProcessId=$($_.Id)").CommandLine -like "*ballast-rec-profile*" } | Stop-Process -Force
Write-Output "saved $Out"
