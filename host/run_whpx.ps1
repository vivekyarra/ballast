# Boot the Ballast QNX image with QEMU for Windows on the Windows Hypervisor Platform (WHPX),
# instead of QEMU/KVM nested inside WSL2. This removes one virtualization layer
# (Windows -> Hyper-V -> QNX instead of Windows -> Hyper-V -> WSL2 -> KVM -> QNX).
#
#   powershell -ExecutionPolicy Bypass -File host\run_whpx.ps1            check, build, boot
#   powershell -ExecutionPolicy Bypass -File host\run_whpx.ps1 -NoBuild   boot the last build
#
# One-time setup (administrator PowerShell), then reboot:
#   Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All
#   winget install --id SoftwareFreedomConservancy.QEMU -e
# Same ports as the WSL2 path: ssh -p 2222 root@localhost, http://localhost:8080/, C37.118 on 4712.
param([switch]$NoBuild, [string]$Distro = "Ubuntu", [int]$Cpus = 4, [string]$Ram = "1G")
$ErrorActionPreference = "Stop"

# 1. Windows Hypervisor Platform (reading the state needs no administrator rights)
$st = (Get-CimInstance Win32_OptionalFeature -Filter "Name='HypervisorPlatform'").InstallState
if ($st -ne 1) {
  Write-Host "Windows Hypervisor Platform is not enabled. In an ADMINISTRATOR PowerShell run:" -ForegroundColor Yellow
  Write-Host "  Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All"
  Write-Host "then reboot and run this script again."
  exit 1
}

# 2. QEMU for Windows
$qemu = @("$env:ProgramFiles\qemu\qemu-system-x86_64.exe") + @((Get-Command qemu-system-x86_64 -ErrorAction SilentlyContinue).Source) |
        Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $qemu) {
  Write-Host "QEMU for Windows is not installed. Install it with:" -ForegroundColor Yellow
  Write-Host "  winget install --id SoftwareFreedomConservancy.QEMU -e"
  exit 1
}

# 3. Build the image in WSL2. BALLAST_KVM=0: no KVM-specific TSC override, QNX calibrates its
#    own clock under WHPX. Check it after boot with host/clockcheck.sh (guest vs host time).
$repoWsl = (wsl -d $Distro -e wslpath -a ($PSScriptRoot + "\..")).Trim()
if (-not $NoBuild) {
  wsl -d $Distro -e bash -lc "cd '$repoWsl' && BALLAST_KVM=0 bash host/build_image.sh"
  if ($LASTEXITCODE -ne 0) { Write-Host "image build failed"; exit 1 }
}

# 4. Copy the image out of the WSL file system (QEMU reads local files fastest)
$vmWsl = (wsl -d $Distro -e bash -lc 'echo ${BALLAST_VM:-$HOME/ballast-vm}/output').Trim()
$dst = Join-Path $env:LOCALAPPDATA "ballast-whpx"
New-Item -ItemType Directory -Force $dst | Out-Null
foreach ($f in "ifs.bin", "disk-qemu.vmdk") {
  $src = (wsl -d $Distro -e wslpath -w "$vmWsl/$f").Trim()
  Copy-Item $src (Join-Path $dst $f) -Force
}

# 5. Boot
Write-Host "Booting QNX under WHPX: ssh -p 2222 root@localhost   http://localhost:8080/   (Ctrl-A X to quit)" -ForegroundColor Green
& $qemu -accel whpx -smp $Cpus -m $Ram `
  -kernel (Join-Path $dst "ifs.bin") `
  -drive "file=$(Join-Path $dst 'disk-qemu.vmdk'),if=ide,id=drv0" `
  -netdev "user,id=net0,hostfwd=tcp::2222-:22,hostfwd=tcp::8080-:8080,hostfwd=tcp::4712-:4712" `
  -device virtio-net-pci,netdev=net0 `
  -nographic -serial mon:stdio
