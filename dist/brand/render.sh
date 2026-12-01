#!/bin/sh
# Renders the Home Assistant brand images (custom_components/trebucket/brand)
# from these SVGs. Needs inkscape (for the name, as paths) and rsvg-convert.
set -e
cd "$(dirname "$0")"
out=../../custom_components/trebucket/brand
mkdir -p "$out"
rsvg-convert -w 256 -h 256 icon.svg -o "$out/icon.png"
rsvg-convert -w 512 -h 512 icon.svg -o "$out/icon@2x.png"
for l in logo dark_logo; do
    inkscape "$l.svg" --export-text-to-path --export-type=png --export-height=128 --export-filename="$out/$l.png" 2>/dev/null
    inkscape "$l.svg" --export-text-to-path --export-type=png --export-height=256 --export-filename="$out/$l@2x.png" 2>/dev/null
done
