# One full-screen frame of a page in kiosk Chrome:
#   powershell -ExecutionPolicy Bypass -File host\screenshot_page.ps1 -Url <url> -Out <png> [-Wait 15]
# Needs Chrome and ffmpeg (on PATH, or set $env:FFMPEG).
param([string]$Url, [string]$Out, [int]$Wait = 15)
$ff = if ($env:FFMPEG) { $env:FFMPEG } else { "ffmpeg" }
$prof = Join-Path $env:TEMP "ballast-shot-kiosk"
Start-Process "C:\Program Files\Google\Chrome\Application\chrome.exe" -ArgumentList "--user-data-dir=`"$prof`"","--no-first-run","--kiosk","--app=$Url" | Out-Null
Start-Sleep $Wait
& $ff -hide_banner -loglevel error -y -f gdigrab -draw_mouse 0 -i desktop -frames:v 1 $Out
Get-CimInstance Win32_Process -Filter "Name='chrome.exe'" | Where-Object { $_.CommandLine -like "*ballast-shot-kiosk*" } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
