#!/bin/sh
#
# Reads images written by other programs, see images/make.py, and writes
# and reads back every format.

set -e
og=../src/outguess
src=${srcdir:-.}
img=$src/images

hide() {
	$og -q -k key -d "$src/message.txt" "$@"
}

reveal() {
	$og -q -k key -r "$1" og-formats.out
	cmp "$src/message.txt" og-formats.out
}

# Covers with the same pixels give the same output:
# same <output extension> <reference> <cover>...
same() {
	ext=$1
	ref=$2
	shift 2
	hide "$img/$ref" "og-ref.$ext"
	for cover in "$@"; do
		hide "$img/$cover" "og-same.$ext"
		if ! cmp -s "og-ref.$ext" "og-same.$ext"; then
			echo "$cover is not read like $ref"
			exit 1
		fi
		echo "$cover is read like $ref"
	done
}

same png cover.png cover-adam7.png cover-16.png cover.webp
same png cover-rgba.png cover-rgba.webp
same png cover-gray.png cover-gray16.png
same png cover-pal.png

# Covers that are converted
hide "$img/cover-progressive.jpg" og-converted.png
reveal og-converted.png
echo "hid a message in cover-progressive.jpg"
hide "$img/cover-lossy.webp" og-converted.webp
reveal og-converted.webp

# Every writer keeps the pixels and the alpha channel
for ext in png webp; do
	hide "$img/cover-rgba.png" "og-alpha.$ext"
	reveal "og-alpha.$ext"
	$og -c "og-alpha.$ext" 2>&1 | grep RGBA
	hide "og-alpha.$ext" "og-alpha-$ext.png"
	cmp og-alpha-png.png "og-alpha-$ext.png"
	echo "$ext keeps the pixels"
done

# Gray stays gray in PNG
hide "$img/cover-gray.png" og-gray.png
reveal og-gray.png
$og -c og-gray.png 2>&1 | grep gray

# The input format is detected from the content
cp "$img/cover.webp" og-webp.jpg
hide og-webp.jpg og-detected
$og -c og-detected 2>&1 | grep WebP
reveal og-detected
