#!/bin/sh
#
# Truncated and corrupted images have to fail cleanly, or still work.

set -e
og=../src/outguess
src=${srcdir:-.}

# The bundled JPEG library shifts negative values, which sanitizers report
clean() {
	"$@" > og-damaged.log 2>&1 && rc=0 || rc=$?
	if [ "$rc" -gt 1 ] || grep "Sanitizer\|runtime error" og-damaged.log |
	    grep -qv "jpeg-6b-steg/"
	then
		cat og-damaged.log
		echo "Exit status $rc: $*"
		exit 1
	fi
}

try() {
	clean $og -q -k key -d "$src/message.txt" og-damaged og-damaged.png
	clean $og -q -k key -r og-damaged og-damaged.out
}

# Writing has to be clean as well
clean $og -q -k key -d "$src/message.txt" "$src/images/cover.png" og-damaged.png

for image in "$src"/images/cover*.* "$src/test.jpg"; do
	echo "Damaging $image"
	for size in 0 2 5 10 20 40 60 100 200 500 1000 2000; do
		head -c $size "$image" > og-damaged
		try
	done
	for offset in 1 3 6 9 12 15 18 22 26 30 40 50 60 80 120 200; do
		cp "$image" og-damaged
		printf '\377\377\377\377\177' |
		    dd of=og-damaged bs=1 seek=$offset conv=notrunc 2> /dev/null
		try
	done
done

# A 32x32 gray PNG of value 0x20 with transparent color 0x0120, of which
# only the bits of the bit depth count, so all of it is transparent
printf '\211PNG\r\n\032\n\000\000\000\015IHDR\000\000\000\040\000\000\000\040' \
    > og-damaged-trns.png
printf '\010\000\000\000\000\126\021\045\050\000\000\000\002tRNS\001\040' \
    >> og-damaged-trns.png
printf '\124\346\334\261\000\000\000\026IDAT\170\332\143\120\040\000\030' \
    >> og-damaged-trns.png
printf '\106\025\214\052\030\125\060\122\025\000\000\023\230\200\001\112' \
    >> og-damaged-trns.png
printf '\315\102\074\000\000\000\000IEND\256\102\140\202' >> og-damaged-trns.png
printf 'x' > og-damaged.msg
$og -q -k key -d og-damaged.msg og-damaged-trns.png og-damaged-trns.webp

# The same with a palette that is not needed and has no complete entry
head -c 33 og-damaged-trns.png > og-damaged-plte.png
printf '\000\000\000\001PLTE\000\311H\342\177' >> og-damaged-plte.png
tail -c +34 og-damaged-trns.png >> og-damaged-plte.png
$og -q -k key -d og-damaged.msg og-damaged-plte.png og-damaged-plte.webp
