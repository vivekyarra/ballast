#!/bin/bash
# Boot the Ballast QNX image headless with a given disk/CPU configuration and report the result.
#   host/test_boot.sh <tcg|kvm-ide|kvm-ahci> [seconds]
cfg=${1:-tcg}; secs=${2:-120}
cd "${BALLAST_VM:-$HOME/ballast-vm}"
case $cfg in
  tcg)      A=(-cpu max);                     D=(-drive file=output/disk-qemu.vmdk,if=ide,id=drv0) ;;
  kvm-ide)  A=(-enable-kvm -cpu host);        D=(-drive file=output/disk-qemu.vmdk,if=ide,id=drv0) ;;
  kvm-nvme) A=(-enable-kvm -cpu host); D=(-drive file=output/disk-qemu.vmdk,if=none,id=drv0 -device nvme,serial=ballast0,drive=drv0) ;;
  tcg-nvme) A=(-cpu max);              D=(-drive file=output/disk-qemu.vmdk,if=none,id=drv0 -device nvme,serial=ballast0,drive=drv0) ;;
  kvm-irqoff)   A=(-enable-kvm -cpu host -machine pc,kernel-irqchip=off); D=(-drive file=output/disk-qemu.vmdk,if=ide,id=drv0) ;;
  kvm-irqsplit) A=(-enable-kvm -cpu host -machine q35,kernel-irqchip=split); D=(-drive file=output/disk-qemu.vmdk,if=ide,id=drv0) ;;
  kvm-ahci) A=(-enable-kvm -cpu host -machine q35)
            D=(-drive file=output/disk-qemu.vmdk,if=none,id=drv0 -device ahci,id=ahci -device ide-hd,drive=drv0,bus=ahci.0) ;;
esac
log=/tmp/boot_$cfg.log; rm -f "$log"
timeout "$secs" qemu-system-x86_64 -smp 4 "${A[@]}" -m 1G "${D[@]}" -kernel output/ifs.bin \
  -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
  -nographic -serial file:"$log" -monitor none </dev/null >/dev/null 2>&1
echo "=== $cfg"
grep -aE 'hd0|mount|giving|complete|Ballast|ballast|login' "$log" | head -20
