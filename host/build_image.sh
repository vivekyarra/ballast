#!/bin/bash
# Build a bootable QNX 8.0 x86_64 image containing Ballast, and (optionally) run it in QEMU.
#
#   host/build_image.sh            build image only
#   host/build_image.sh run        build, then boot in QEMU (KVM) in the foreground
#   host/build_image.sh runbg      build, then boot headless; serial log in $VM/output/qemu.out
#
# Networking: QEMU user-mode NAT with port forwards, so it works under WSL2 without bridges:
#   ssh -p 2222 root@localhost      (QNX shell)
#   http://localhost:8080/          (Ballast wall / console / rack pages)
set -e
REPO="$(cd "$(dirname "$0")/.." && pwd)"
VM="${BALLAST_VM:-$HOME/ballast-vm}"
SDP="${QNX_SDP:-$HOME/qnx800}"
source "$SDP/qnxsdp-env.sh" >/dev/null

echo "== Cross-compiling Ballast for QNX 8.0 x86_64"
make -C "$REPO" qnx ARCH=x86_64 >/dev/null

[ -f "$HOME/.ssh/id_ed25519.pub" ] || ssh-keygen -q -t ed25519 -N '' -f "$HOME/.ssh/id_ed25519"

mkdir -p "$VM/local/snippets"
cd "$VM"

# ---- files placed on the system partition (mounted at /system) ----
{
  for b in ballast-plant ballast-rec ballast-ctl ballast-ops ballast-dev; do
    echo "[perms=755] opt/ballast/bin/$b=$REPO/build/qnx-x86_64/$b"
  done
  echo "[perms=755] opt/ballast/ballast-start.sh=$REPO/target/qnx/ballast-start.sh"
  (cd "$REPO/web" && find . -type f | sed 's|^\./||') | while read -r f; do
    echo "[perms=444] opt/ballast/web/$f=$REPO/web/$f"
  done
} > local/snippets/system_files.custom

# ---- clock: under nested KVM (WSL2) QNX's TSC calibration is wrong (guest time ran ~8x fast),
#      so tell startup-x86 the real cycle-counter frequency. Not needed under TCG. ----
rm -f local/snippets/definitions.custom
if [ "${BALLAST_KVM:-1}" = 1 ] && [ -w /dev/kvm ]; then
  MHZ=$(dmesg 2>/dev/null | sed -n 's/.*tsc: Detected \([0-9.]*\) MHz.*/\1/p' | head -1)
  [ -n "$MHZ" ] || MHZ=$(awk -F: '/cpu MHz/{gsub(/ /,"",$2); print $2; exit}' /proc/cpuinfo)
  HZ=$(python3 -c "print(int(float('$MHZ') * 1e6))")
  echo "== KVM: setting QNX cycle-counter frequency to $HZ Hz"
  printf '#undef __EXTRA_STARTUP_OPTIONS__\n#define __EXTRA_STARTUP_OPTIONS__ -f %s,%s\n' "$HZ" "$HZ" > local/snippets/definitions.custom
fi

# ---- started at the end of boot ----
cat > local/snippets/post_start.custom <<'EOF'
echo "Starting Ballast"
BALLAST_BIN=/system/opt/ballast/bin BALLAST_WEB=/system/opt/ballast/web BALLAST_EVENTS=/data/ballast/events /system/opt/ballast/ballast-start.sh 8080 5
EOF

# mkqnximage's boot script waits only ~5 s for the disk (/dev/hd0). Under KVM nested in WSL2 the
# IDE driver needs longer, so use a private copy of the tool with a 60 s wait. mkqnximage prefers a
# 'tool_dir' next to its own script, so the SDP install itself is left untouched.
TOOLS="$HOME/.cache/ballast-mkqnximage"
if [ ! -x "$TOOLS/mkqnximage" ]; then
  rm -rf "$TOOLS"; mkdir -p "$TOOLS"
  cp "$SDP/host/common/bin/mkqnximage" "$TOOLS/"
  cp -r "$SDP/host/common/mkqnximage" "$TOOLS/tool_dir"
  sed -i 's|^waitfor /dev/hd0$|waitfor /dev/hd0 60|' "$TOOLS/tool_dir/inputs/startup.sh"
fi

echo "== Building QNX image in $VM"
"$TOOLS/mkqnximage" --type=qemu --arch=x86_64 --cpu=4 --ram=1G --hostname=ballast \
           --ssh-ident="$HOME/.ssh/id_ed25519.pub" --noprompt --force --build

[ "$1" = run ] || [ "$1" = runbg ] || { echo "Image ready: $VM/output"; exit 0; }

# KVM when available (works under WSL2 thanks to the longer disk wait above); BALLAST_KVM=0 forces TCG.
KVM=(-cpu max)
[ "${BALLAST_KVM:-1}" = 1 ] && [ -w /dev/kvm ] && KVM=(-enable-kvm -cpu host)
ARGS=(-smp 4 "${KVM[@]}" -m 1G
      -drive file=output/disk-qemu.vmdk,if=ide,id=drv0
      -kernel output/ifs.bin
      -netdev user,id=net0,hostfwd=tcp::2222-:22,hostfwd=tcp::8080-:8080
      -device virtio-net-pci,netdev=net0
      -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0
      -pidfile output/qemu.pid -nographic)
pkill -F output/qemu.pid 2>/dev/null || true
if [ "$1" = runbg ]; then
  rm -f output/qemu.out
  qemu-system-x86_64 "${ARGS[@]}" -serial file:output/qemu.out </dev/null >/dev/null 2>&1 &
  echo "QNX booting headless (serial log: $VM/output/qemu.out). SSH: ssh -p 2222 root@localhost"
else
  qemu-system-x86_64 "${ARGS[@]}" -serial mon:stdio
fi
