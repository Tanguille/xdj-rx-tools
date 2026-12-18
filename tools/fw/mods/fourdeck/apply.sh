#!/usr/bin/env bash
# fourdeck mod (experiment): auxiliary decks 3 and 4 mixed into channels 1 and 2 - xdjmod module
# aux.c + layers.c + screen.c. Not in any release. Quick boot: tools/fw/make-mod-sd.sh fourdeck
# FOURDECK=native builds native.c instead: does rbp boot with four stock Players?
#   tools/fw/mods/fourdeck/apply.sh UNPACKED OVERLAY
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
case "${FOURDECK:-aux}" in
  aux)    SRC=("$HERE/aux.c" "$HERE/layers.c" "$HERE/screen.c" "$HERE/fourdeck.h") ;;
  native) SRC=("$HERE/native.c") ;;
esac
"$HERE/../preload/apply.sh" "$1" "$2" "${SRC[@]}"
echo "fourdeck: ${FOURDECK:-aux} (experiment)"
