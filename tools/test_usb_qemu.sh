#!/bin/sh
# Multi-controller USB test under QEMU.
# usage: test_usb_qemu.sh MODE path/to/moduos.iso
# MODE: all   - two each of UHCI, OHCI, EHCI and xHCI, a keyboard or mouse on each
#       empty - same controllers, nothing plugged in (hotplug from the monitor)
#       comp  - two Intel-style EHCI controllers with UHCI companions
# Serial log: usb_serial.log. QEMU monitor: this terminal.
set -eu
[ $# -eq 2 ] || { sed -n '2,8p' "$0"; exit 1; }
MODE=$1
ISO=$2

CTRL="-device piix3-usb-uhci,id=uhci0 -device piix3-usb-uhci,id=uhci1
      -device pci-ohci,id=ohci0      -device pci-ohci,id=ohci1
      -device usb-ehci,id=ehci0      -device usb-ehci,id=ehci1
      -device qemu-xhci,id=xhci0     -device qemu-xhci,id=xhci1"

case $MODE in
all)
    DEVS="$CTRL
      -device usb-kbd,bus=uhci0.0   -device usb-mouse,bus=uhci1.0
      -device usb-kbd,bus=ohci0.0   -device usb-mouse,bus=ohci1.0
      -device usb-kbd,bus=ehci0.0   -device usb-mouse,bus=ehci1.0
      -device usb-kbd,bus=xhci0.0   -device usb-mouse,bus=xhci1.0" ;;
empty)
    DEVS="$CTRL" ;;
comp)
    # The keyboards are forced to full speed, so EHCI must hand them over.
    DEVS="-device ich9-usb-ehci1,id=ehciA,addr=0x1d.7,multifunction=on
      -device ich9-usb-uhci1,masterbus=ehciA.0,firstport=0,addr=0x1d.0,multifunction=on
      -device ich9-usb-uhci2,masterbus=ehciA.0,firstport=2,addr=0x1d.1
      -device ich9-usb-uhci3,masterbus=ehciA.0,firstport=4,addr=0x1d.2
      -device ich9-usb-ehci2,id=ehciB,addr=0x1a.7,multifunction=on
      -device ich9-usb-uhci4,masterbus=ehciB.0,firstport=0,addr=0x1a.0,multifunction=on
      -device ich9-usb-uhci5,masterbus=ehciB.0,firstport=2,addr=0x1a.1
      -device ich9-usb-uhci6,masterbus=ehciB.0,firstport=4,addr=0x1a.2
      -device usb-kbd,bus=ehciA.0,usb_version=1
      -device usb-kbd,bus=ehciB.0,usb_version=1" ;;
*)
    echo "unknown mode: $MODE" >&2; exit 1 ;;
esac

# shellcheck disable=SC2086  # DEVS is a list of arguments
exec qemu-system-x86_64 -machine pc -m 1G -cdrom "$ISO" -boot d \
    -serial file:usb_serial.log -monitor stdio $DEVS
