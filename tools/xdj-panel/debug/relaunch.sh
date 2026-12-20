#!/usr/bin/env bash
# Debug launcher for the XDJ-RX emulator (gdb + monitor/serial sockets + audio).
# Mirrors the proven prior-session config (single-core, snapshot drives, usb-hub
# cold, gdb on :1234). XDJ_AUDIO_DEBUG=1 prints per-channel SDMA peaks.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."   # repo root
Q=build/qemu
QEMU="${QEMU:-$(ls build/qemu-src/*/build/qemu-system-arm 2>/dev/null | sort -V | tail -1)}"   # highest version
# Boot blobs (vmlinux/atags/tramp): XDJ_BOOT_DIR overrides build/qemu -- e.g. the output of
# `xdj nand boot <nand-flash.img> <dir>` for a NAND boot (docs/firmware-update-and-nand.md).
B="${XDJ_BOOT_DIR:-$Q}"
BOOT_ARGS=(-device loader,file="$B/vmlinux.bin",addr=0x10008000,force-raw=on
           -device loader,file="$B/atags.bin",addr=0x10000100,force-raw=on
           -device loader,file="$B/tramp.bin",addr=0x10000000,cpu-num=0)
# XDJ_BOOT_ROM=1 (an installed NAND unit): no loaders -- the emulated boot ROM boots the
# unit's own u-boot from the NAND, which boots the kernel.
[ "${XDJ_BOOT_ROM:-0}" != "0" ] && BOOT_ARGS=()
# SD card: build/qemu/nand.img (the dev SD test bed) unless XDJ_SD=none (a NAND unit has none) or
# XDJ_SD=<image> (a modded copy, tools/fw/make-mod-sd.sh).
SD_ARGS=(-drive if=none,id=xdjsd,file="${XDJ_SD:-$Q/nand.img}",format=raw,snapshot=on)
[ "${XDJ_SD:-}" = "none" ] && SD_ARGS=()

# Control sockets (opt-in). Set XDJ_RUNTIME_DIR to push panel controls over
# the QEMU chardevs (id=xdjctrl = sub-ucom snapshot, id=xdjkey = mainkey GPIO) per
# instance, instead of the global /tmp/subucom_ctrl + /tmp/mainkey files. UNSET =
# the /tmp-file behavior (inj.py / sweep_*.py and the rest of the file-based
# debug suite keep working unchanged -- the chardev's presence is what switches the
# harness into socket mode, so we add it only when asked). The monitor/serial stay
# on their /tmp paths so mon.py/rsp.py and the panel screendump are unaffected.
CTRL_ARGS=()
if [ -n "${XDJ_RUNTIME_DIR:-}" ]; then
  mkdir -p "$XDJ_RUNTIME_DIR"
  CTRL_ARGS=(-chardev socket,id=xdjctrl,path="$XDJ_RUNTIME_DIR/ctrl.sock",server=on,wait=off
             -chardev socket,id=xdjkey,path="$XDJ_RUNTIME_DIR/key.sock",server=on,wait=off)
  echo "ctrl: xdjctrl=$XDJ_RUNTIME_DIR/ctrl.sock  xdjkey=$XDJ_RUNTIME_DIR/key.sock" >&2
fi

# The serial console stays on /tmp/d_con4.sock (ser.py) and is also logged to
# /tmp/xdj_console.log, which the panel's View > System log tails.

# USB stick backend (id=usbstick) for the post-boot device_add -- only when the image exists.
USBIMG="${XDJUSB:-$(ls test/usb/*.img 2>/dev/null | head -1)}"
USB_ARGS=()
if [ -f "$USBIMG" ]; then
  USB_ARGS=(-drive if=none,id=usbstick,file="$USBIMG",format=raw)   # read/write, like the app
else
  echo "relaunch: no USB image at $USBIMG -- booting without the usbstick backend" >&2
fi

# Window and host audio per OS; XDJDISPLAY / XDJAUDIO override them, as in qemu/watch.sh
# (XDJAUDIO=none = silent).
case "$(uname)" in
  Darwin) DISPLAY_DEF="cocoa,zoom-to-fit=on"; AUDIO_DEF="coreaudio,timer-period=1451" ;;
  *)      DISPLAY_DEF="gtk,zoom-to-fit=on";   AUDIO_DEF="pa,timer-period=1451" ;;
esac
AUDIO_OPT="${XDJAUDIO:-$AUDIO_DEF}"
AUDIO_ARGS=()
[ "$AUDIO_OPT" != "none" ] && AUDIO_ARGS=(-audio "$AUDIO_OPT")

exec env XDJ_AUDIO_DEBUG=1 "$QEMU" \
  -M sabrelite -smp "${XDJ_SMP:-1}" -m 256 -no-reboot \
  -name "Pioneer XDJ-RX (inject/gdb)" \
  -display "${XDJDISPLAY:-$DISPLAY_DEF}" \
  ${AUDIO_ARGS[@]+"${AUDIO_ARGS[@]}"} \
  ${USB_ARGS[@]+"${USB_ARGS[@]}"} \
  -device usb-hub,bus=usb-bus.1,port=1,id=xdjhub \
  ${BOOT_ARGS[@]+"${BOOT_ARGS[@]}"} \
  ${SD_ARGS[@]+"${SD_ARGS[@]}"} \
  -nic user \
  ${CTRL_ARGS[@]+"${CTRL_ARGS[@]}"} \
  -monitor unix:/tmp/d_mon4.sock,server,nowait \
  -chardev socket,id=con0,path=/tmp/d_con4.sock,server=on,wait=off,logfile=/tmp/xdj_console.log \
  -serial chardev:con0 -serial null \
  -gdb tcp:127.0.0.1:1234
