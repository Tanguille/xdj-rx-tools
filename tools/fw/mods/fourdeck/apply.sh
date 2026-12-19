#!/usr/bin/env bash
# fourdeck mod (experiment): auxiliary decks 3 and 4 behind the front DECK / LINE switches -
# xdjmod module aux.c + layers.c + screen.c + view.c. Not in any release; docs/firmware-mods.md section 10d.
# Quick boot: tools/fw/make-mod-sd.sh fourdeck
#   tools/fw/mods/fourdeck/apply.sh UNPACKED OVERLAY
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
"$HERE/../preload/apply.sh" "$1" "$2" "$HERE/aux.c" "$HERE/layers.c" "$HERE/screen.c" "$HERE/view.c" "$HERE/fourdeck.h" "$HERE/screen.h" "$HERE/mix.h" "$HERE/font.h"
echo "fourdeck: 4 DECK MODE row (experiment)"
