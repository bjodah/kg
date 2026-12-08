#!/bin/sh
# Regenerate the PNG and ICO renditions of the icon master.
# Usage: gui_icons.sh OUTDIR   (writes OUTDIR/png/kg-N.png and OUTDIR/kg.ico)
# A maintainer tool: builds and installs use the checked-in output.
set -eu
out=$1
src=$(dirname "$0")/../data/icons/kg.svg
mkdir -p "$out/png"
for s in 16 24 32 48 64 128 256 512; do
	rsvg-convert -w "$s" -h "$s" "$src" -o "$out/png/kg-$s.png"
done
icotool --create -o "$out/kg.ico" \
	"$out"/png/kg-16.png "$out"/png/kg-24.png "$out"/png/kg-32.png \
	"$out"/png/kg-48.png "$out"/png/kg-64.png "$out"/png/kg-128.png \
	"$out"/png/kg-256.png
