#!/bin/sh
# Regenerate the committed macOS app icons from the SVG artwork shared with the
# Linux packages. Run by hand after the artwork changes; needs rsvg-convert.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
assets="$here/../flatpak/assets"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
for pair in Client:Metadesk Manager:MetadeskManager; do
    set="$work/${pair#*:}.iconset"
    mkdir "$set"
    for size in 16 32 128 256 512; do
        rsvg-convert -w "$size" -h "$size" "$assets/org.metadesk.${pair%%:*}.svg" -o "$set/icon_${size}x${size}.png"
        rsvg-convert -w $((size * 2)) -h $((size * 2)) "$assets/org.metadesk.${pair%%:*}.svg" -o "$set/icon_${size}x${size}@2x.png"
    done
    iconutil -c icns "$set" -o "$here/${pair#*:}.icns"
done
