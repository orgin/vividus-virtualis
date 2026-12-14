#!/bin/bash
# release/make_lha.sh: packs the release archive Vividus.lha (in dist/, or $OUT_DIR) from the
# builds (./build.sh) and the files in release/. $LHA names the lha program (default: lha).
#
# Layout:
#   Vividus/                       drawer (+ icon)
#     Install (+ icon)               AmigaOS Installation Utility script
#     Vividus.guide (+ icon)         AmigaGuide manual
#     LICENSE (+ icon)
#     Libs/vividus.library           library/build
#     C/vividusprobe, vividustest, libflush
#     Kickstart/vividus.chip, vividus.library   for the Kickstart (Host/mkkick.py)
#     Monitors/Vividus.info          the monitor's tool types (chip/monitor)
#     Host/mkkick.py                 adds Kickstart modules to a Kickstart.zip (Python 3)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
LHA="${LHA:-lha}"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
mkdir -p "$OUT_DIR" && OUT_DIR="$(cd "$OUT_DIR" && pwd)"   # absolute: lha runs in the stage folder
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

lib="$ROOT/library/build/vividus.library"
test="$ROOT/library/build/vividustest"
probe="$ROOT/tools/vividusprobe/vividusprobe"
flush="$ROOT/tools/libflush/libflush"
chip="$ROOT/chip/build/vividus.chip"
mon="$ROOT/chip/monitor/Vividus.info"
mkkick="$ROOT/tools/mkkick.py"
for f in "$lib" "$test" "$probe" "$flush" "$chip" "$mon" "$mkkick"; do
	[ -f "$f" ] || { echo "missing: $f (./build.sh builds it)" >&2; exit 1; }
done
# only plain builds of the chip: no statistics, test or timing switch (tools/build_variants.sh
# lists them). vividus.library's one switch (VGPU_NOTIFY_TIMING) leaves no string to test for.
for w in '\[ops\]' 'TEST BUILD' 'updates in'; do
	if strings "$chip" | grep -- "$w" > /dev/null; then  # (not grep -q: it ends the pipe early, and under pipefail that hid the match)
		echo "$chip is a test build ($w): build it with plain make" >&2; exit 1
	fi
done

D="$STAGE/Vividus"
mkdir -p "$D/Libs" "$D/C" "$D/Kickstart" "$D/Monitors" "$D/Host"
cp "$lib" "$D/Libs/"
cp "$probe" "$test" "$flush" "$D/C/"
cp "$chip" "$lib" "$D/Kickstart/"
cp "$mon" "$D/Monitors/"
cp "$mkkick" "$D/Host/"
cp "$HERE/Install" "$D/"
# Amiga text: ISO-8859-1, LF line ends
iconv -f UTF-8 -t ISO-8859-1 "$HERE/Vividus.guide" > "$D/Vividus.guide"
iconv -f UTF-8 -t ISO-8859-1 "$ROOT/LICENSE" > "$D/LICENSE"
cp "$HERE/icons/Vividus.info" "$STAGE/"
cp "$HERE/icons/Install.info" "$HERE/icons/LICENSE.info" "$D/"
cp "$HERE/icons/Guide.info" "$D/Vividus.guide.info"
for d in Libs C Kickstart Monitors Host; do
	cp "$HERE/icons/$d.info" "$D/"
done

mkdir -p "$OUT_DIR"
out="$OUT_DIR/Vividus.lha"
rm -f "$out"
(cd "$STAGE" && "$LHA" aq2o5 "$out" Vividus.info Vividus)
"$LHA" l "$out"
for f in "$lib" "$chip" "$probe"; do strings "$f" | grep -m1 '\$VER' || true; done
echo "-> $out"
