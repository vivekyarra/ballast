#!/bin/bash
# One command: build Ballast for QNX 8.0, boot it in QEMU/KVM, and print where to point each device.
#   bash host/demo.sh          (from WSL)   or double-click host\demo.cmd (from Windows)
# The QNX serial console stays in this terminal; type <ctrl>a x to stop the VM.
cd "$(dirname "$0")/.."

lan_ip() {   # the Windows host's Wi-Fi/Ethernet address, via WSL interop
  powershell.exe -NoProfile -Command \
    "(Get-NetIPConfiguration | Where-Object { \$_.IPv4DefaultGateway -and \$_.NetAdapter.Status -eq 'Up' } | Select-Object -First 1).IPv4Address.IPAddress" \
    2>/dev/null | tr -d '\r'
}
IP=$(lan_ip)
B=$'\e[1m'; N=$'\e[0m'
cat <<EOF

${B}Ballast on QNX 8.0${N}  (booting takes ~2 minutes; the QNX console follows below)

  On this laptop:   http://localhost:8080/wall.html      (control-room wall)
                    http://localhost:8080/console.html   (operator console)
  QNX shell:        ssh -p 2222 root@localhost   then:  cat /dev/ballast/status
EOF
if [ -n "$IP" ]; then cat <<EOF

  Other devices on your Wi-Fi (run host\\enable_lan_access.ps1 once, as administrator):
    TV / display    http://$IP:8080/wall.html
    iPad            http://$IP:8080/console.html
    Phones          http://$IP:8080/rack.html   (or scan the QR code on the wall)

  Film: on the iPad press "Run commissioning test" - the wall captions every phase and
  ends with the certificate.
EOF
fi
echo
exec bash host/build_image.sh run
