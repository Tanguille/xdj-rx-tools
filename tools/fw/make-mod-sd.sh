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

die() { printf 'make-mod-sd: %s\n' "$*" >&2; exit 1; }

# Prefer the Homebrew keg, as the stock SD builder does.
find_tool() {
  local dir
  for dir in /opt/homebrew/opt/e2fsprogs/sbin /usr/local/opt/e2fsprogs/sbin \
             /opt/homebrew/sbin /usr/sbin /sbin; do
    if [ -x "$dir/$1" ]; then
      printf '%s\n' "$dir/$1"
      return
    fi
  done
  command -v "$1" || die "need $1 (e2fsprogs)"
}

# debugfs parses its own command strings, independently of the shell.
quote_path() {
  case "$1" in
    *'"'*|*$'\n'*|*$'\r'*) die "unsupported character in debugfs path: $1" ;;
  esac
  printf '"%s"' "$1"
}

guest_mode() { sed -n 's/.*Type: regular *Mode: *\([0-7]*\).*/\1/p'; }

DEBUGFS=$(find_tool debugfs)
E2FSCK=$(find_tool e2fsck)
APL="$OUT/overlay/pioneer/pioneer/apl_start"
apl_arg=$(quote_path "$APL")
host_os=$(uname -s)

mkdir -p "$OUT"
[ ! "$OUT" -ef build/qemu ] || die "OUTDIR is build/qemu: it would replace the stock image"
# Two builds into one OUTDIR would share the staging files.
dump='' lockdir=''
trap 'rm -f "$dump"; [ -z "$lockdir" ] || rmdir "$lockdir"' EXIT
if command -v flock >/dev/null; then
  exec 9>"$OUT/.lock"
  flock -n 9 || die "another build is using $OUT"
else                                        # macOS
  mkdir "$OUT/.lockdir" 2>/dev/null || die "another build is using $OUT (if not: rmdir $OUT/.lockdir)"
  lockdir="$OUT/.lockdir"
fi
rm -rf "$OUT/overlay" "$OUT/xdjmod"
mkdir -p "$OUT/overlay/pioneer/pioneer"
if [ ! -d "$OUT/unpacked" ]; then         # renamed when complete: a partial unpack is redone
  rm -rf "$OUT/unpacked.new"
  "$XDJ" fw unpack build/XDJ-RX_v221.zip "$OUT/unpacked.new" >/dev/null
  mv "$OUT/unpacked.new" "$OUT/unpacked"
fi
# The test bed adds lines to apl_start (GUI mount, network): mods must edit that copy.
# Built aside and renamed when verified: an interrupted run keeps the last good image.
cp build/qemu/nand.img "$OUT/nand.img.new"
IMG="$OUT/nand.img.new?offset=$P1_OFFSET"
"$DEBUGFS" -R "dump /root/pioneer/apl_start $apl_arg" "$IMG" 2>/dev/null
[ -s "$APL" ] || die "could not extract apl_start from the test bed"
for m in ${MODS//,/ }; do "tools/fw/mods/$m/apply.sh" "$OUT/unpacked" "$OUT/overlay"; done

CMDS="$OUT/debugfs.cmds"; : > "$CMDS"
sources=() guests=() modes=()
put() {  # OVERLAY_DIR GUEST_DIR: every file below it, root-owned; a file it replaces keeps its mode
  local f g f_arg g_arg mode
  [ -d "$1" ] || return 0
  while IFS= read -r -d '' f; do
    g="$2/${f#"$1"/}"
    f_arg=$(quote_path "$f")
    g_arg=$(quote_path "$g")
    mode=$("$DEBUGFS" -R "stat $g_arg" "$IMG" 2>/dev/null | guest_mode)
    if [ -z "$mode" ]; then
      if [ "$host_os" = Darwin ]; then
        mode=$(stat -f '%Lp' "$f") || die "could not read permissions for $f"
      else
        mode=$(stat -c '%a' "$f") || die "could not read permissions for $f"
      fi
    fi
    [[ "$mode" =~ ^[0-7]{1,4}$ ]] || die "invalid permissions for $f"
    printf -v mode '%04o' "0$mode"
    printf 'rm %s\nwrite %s %s\nsif %s mode 010%s\nsif %s uid 0\nsif %s gid 0\n' \
      "$g_arg" "$f_arg" "$g_arg" "$g_arg" "$mode" "$g_arg" "$g_arg" >> "$CMDS"
    sources+=("$f"); guests+=("$g_arg"); modes+=("$mode")
  done < <(find "$1" -type f ! -name '.xdj-*' -print0)
}
put "$OUT/overlay/pioneer" /root
put "$OUT/overlay/rootfs" ""
"$DEBUGFS" -w -f "$CMDS" "$IMG" >"$OUT/debugfs.log" 2>&1

# debugfs can report a failed write yet finish with status zero.
dump=$(mktemp "$OUT/verify.XXXXXXXX")
dump_arg=$(quote_path "$dump")
for i in "${!sources[@]}"; do
  installed=$("$DEBUGFS" -R "stat ${guests[i]}" "$IMG" 2>/dev/null | guest_mode)
  [ "$installed" = "${modes[i]}" ] || die "could not set permissions for ${guests[i]}"
  rm -f "$dump"
  "$DEBUGFS" -R "dump ${guests[i]} $dump_arg" "$IMG" 2>/dev/null
  cmp -s "${sources[i]}" "$dump" || die "could not install ${guests[i]}"
done
"$E2FSCK" -fn "$IMG" 2>&1 | tail -1
mv "$OUT/nand.img.new" "$OUT/nand.img"
echo "$OUT/nand.img: test bed + $MODS"
