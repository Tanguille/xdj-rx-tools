#!/usr/bin/env bash
# Put feature mods on a COPY of the SD test-bed image, for a quick boot of a mod without
# building and installing an update. The stock image (build/qemu/nand.img) is not changed.
# Needs e2fsprogs (debugfs), no root.
#
#   tools/fw/make-mod-sd.sh MOD[,MOD...] [OUTDIR]      default OUTDIR: build/mod-sd
#   XDJ_SD=build/mod-sd/nand.img tools/xdj-panel/debug/relaunch.sh
set -euo pipefail
cd "$(dirname "$0")/../.."
MODS="${1:?mods, e.g. fps}"; OUT="${2:-build/mod-sd}"
XDJ=crates/xdj-fw/target/release/xdj
P1_OFFSET=$((4096 * 512))                      # partition 1 = rootfs (qemu/build-nand.py P1_START)

rm -rf "$OUT/overlay" "$OUT/xdjmod"; mkdir -p "$OUT/overlay"
[ -d "$OUT/unpacked" ] || "$XDJ" fw unpack build/XDJ-RX_v221.zip "$OUT/unpacked" >/dev/null
# The test bed adds lines to apl_start (GUI mount, network): mods must edit that copy.
cp build/qemu/nand.img "$OUT/nand.img"
IMG="$OUT/nand.img?offset=$P1_OFFSET"
debugfs -R "dump /root/pioneer/apl_start $OUT/apl_start.sd" "$IMG" 2>/dev/null
mkdir -p "$OUT/overlay/pioneer/pioneer"; cp "$OUT/apl_start.sd" "$OUT/overlay/pioneer/pioneer/apl_start"
for m in ${MODS//,/ }; do "tools/fw/mods/$m/apply.sh" "$OUT/unpacked" "$OUT/overlay"; done

CMDS="$OUT/debugfs.cmds"; : > "$CMDS"
put() {  # OVERLAY_DIR GUEST_DIR: every file below it, root-owned; a file it replaces keeps its mode
  local f g mode
  [ -d "$1" ] || return 0
  while IFS= read -r f; do
    g="$2/${f#"$1"/}"
    mode=$(debugfs -R "stat $g" "$IMG" 2>/dev/null | sed -n 's/.*Mode: *\([0-7]*\).*/\1/p')
    printf 'rm %s\nwrite %s %s\nsif %s mode 010%s\nsif %s uid 0\nsif %s gid 0\n' \
      "$g" "$f" "$g" "$g" "${mode:-$(stat -c 0%a "$f")}" "$g" "$g" >> "$CMDS"
  done < <(find "$1" -type f ! -name '.xdj-*')
}
put "$OUT/overlay/pioneer" /root
put "$OUT/overlay/rootfs" ""
debugfs -w -f "$CMDS" "$IMG" >"$OUT/debugfs.log" 2>&1
e2fsck -fn "$IMG" 2>&1 | tail -1
echo "$OUT/nand.img: test bed + $MODS"
