#!/bin/sh
#
# Invalid use has to fail with exit status 1 instead of crashing.

set -e
og=../src/outguess
src=${srcdir:-.}

fails() {
	"$@" > /dev/null 2>&1 && rc=0 || rc=$?
	if [ "$rc" -ne 1 ]; then
		echo "Expected exit status 1, got $rc: $*"
		exit 1
	fi
}

$og -h | grep "OutGuess"
fails $og
fails $og -k key -d "$src/message.txt" "$src/test.jpg" og-errors.gif
fails $og -k key -d "$src/message.txt" "$src/test.jpg" og-errors.xyz
fails $og -k key -d "$src/message.txt" "$src/test.jpg" og-errors.tif
printf 'GIF89a' > og-errors.gifdata
fails $og -k key -d "$src/message.txt" og-errors.gifdata og-errors.png
fails $og -k key -d "$src/message.txt" "$src/message.txt" og-errors.png
fails $og -k key -d "$src/message.txt" -i 70000 "$src/test.jpg" og-errors.jpg
fails $og -k key -d "$src/message.txt" -D "$src/message.txt" \
    "$src/test.jpg" og-errors.jpg

# A JPEG scan that names a component twice leaves the others undecoded
cp "$src/test.jpg" og-errors-sos.jpg
printf '\000\000\000\000' |
    dd of=og-errors-sos.jpg bs=1 seek=587 conv=notrunc 2> /dev/null
fails $og -c og-errors-sos.jpg

: > og-errors.empty
fails $og -k key -d og-errors.empty "$src/test.png" og-errors.png
dd if=/dev/zero of=og-errors.big bs=1000 count=70 2> /dev/null
fails $og -k key -d og-errors.big "$src/test.png" og-errors.png

# A wrong key is detected with error correction
$og -k key -e -d "$src/message.txt" "$src/test.jpg" og-errors.jpg
fails $og -k wrong -e -r og-errors.jpg og-errors.out

# Called as outguess-extract it writes the bits for outguess-histogram
rm -f outguess-extract
ln -s ../src/outguess outguess-extract
./outguess-extract og-errors.jpg og-errors.bits
../src/outguess-histogram og-errors.bits | grep "^Bits:"
fails ../src/outguess-histogram "$src/test.jpg"
