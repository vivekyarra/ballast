# One full-screen frame of a page in kiosk Chrome:  shot.ps1 -Url <url> -Out <png> [-Wait 15]
param([string]$Url, [string]$Out, [int]$Wait = 15)
$ff = "C:\Users\vivek\Downloads\ffmpeg-8.1.1-essentials_build\bin\ffmpeg.exe"
$prof = Join-Path $env:TEMP "ballast-shot-kiosk"
Start-Process "C:\Program Files\Google\Chrome\Application\chrome.exe" -ArgumentList "--user-data-dir=`"$prof`"","--no-first-run","--kiosk","--app=$Url" | Out-Null
Start-Sleep $Wait
& $ff -hide_banner -loglevel error -y -f gdigrab -draw_mouse 0 -i desktop -frames:v 1 $Out
Get-CimInstance Win32_Process -Filter "Name='chrome.exe'" | Where-Object { $_.CommandLine -like "*ballast-shot-kiosk*" } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
