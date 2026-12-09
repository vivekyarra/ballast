@echo off
rem Double-click: build and boot Ballast on QNX 8.0 (inside WSL), then print the device addresses.
cd /d "%~dp0.."
wsl -d Ubuntu -- bash -lc "cd \"$(wslpath '%CD%')\" && bash host/demo.sh"
pause
