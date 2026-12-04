#!/usr/bin/env bash
# Fetches the firmware the emulated BTT Eddy runs (`scribbler attach ID btt-eddy`): SimpleAF's own
# btteddy.uf2, the file SimpleAF puts onto a real Eddy from the printer (pellcorp/kalico's fw/K1:
# Kalico v2026.08.00-36 with eddy-ng, built with BTT's options - RP2040, no boot loader, flash
# GENERIC_03H with CLKDIV 4, USB). Kalico is GPL-3.0; the file is fetched at a fixed commit and
# checked, not kept in this repository.
#
# usage: fetch-btt-eddy.sh
# Needs: curl (or wget), sha256sum (or shasum).
# Result: $SCRIBBLER_WORK/cache/btt-eddy/btteddy-cd3792bb.uf2
set -euo pipefail
COMMIT=cd3792bb8cf79907c2597c01920e0c32bf6cc3af        # pellcorp/kalico, 2026-10-05 "new btteddy with eddy-ng"
URL=https://raw.githubusercontent.com/pellcorp/kalico/$COMMIT/fw/K1/btteddy.uf2
SHA256=26144d242162fb1bf332226b91bad54e2ac114273b8063ccc17f9cd365618d12
WORK=${SCRIBBLER_WORK:-$HOME/scribbler-work/vm}
OUT=$WORK/cache/btt-eddy
FILE=$OUT/btteddy-cd3792bb.uf2

sum() {
    if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

mkdir -p "$OUT"
if [ -f "$FILE" ] && [ "$(sum "$FILE")" = "$SHA256" ]; then
    echo "there already: $FILE"
    exit 0
fi
TMP=$FILE.part
if command -v curl >/dev/null; then curl -sSfL -o "$TMP" "$URL"; else wget -q -O "$TMP" "$URL"; fi
GOT=$(sum "$TMP")
if [ "$GOT" != "$SHA256" ]; then
    rm -f "$TMP"
    echo "the file at $URL is not the one expected (sha256 $GOT, not $SHA256): not kept" >&2
    exit 1
fi
mv "$TMP" "$FILE"
echo "fetched: $FILE"
