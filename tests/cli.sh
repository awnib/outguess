#!/bin/sh
#
# The command line interface.

set -e
og=../src/outguess
src=${srcdir:-.}
img=$src/images
msg=$src/message.txt

rm -f og-cli*

fails() {
	"$@" > og-cli.err 2>&1 && rc=0 || rc=$?
	if [ "$rc" -ne 1 ]; then
		cat og-cli.err
		echo "Expected exit status 1, got $rc: $*"
		exit 1
	fi
}

$og --version | grep "^formats: JPEG"
$og --help | grep -- "--capacity"

# Long options are the same as short ones
$og -q --key secret --data "$msg" --ecc "$img/cover.png" og-cli1.png
$og -q -k secret -d "$msg" -e "$img/cover.png" og-cli2.png
cmp og-cli1.png og-cli2.png
$og -q --key=secret --reveal --ecc og-cli1.png og-cli.out
cmp "$msg" og-cli.out

# Without -i only the seed of -s is used, also 0
$og -q -k secret -s 0 -d "$msg" "$img/cover.png" og-cli-seed1.png
$og -q -k secret -s 0 -i 1 -d "$msg" "$img/cover.png" og-cli-seed2.png
cmp og-cli-seed1.png og-cli-seed2.png

# The message is written to stdout without a file name
$og -k secret -e -r og-cli1.png > og-cli.out
cmp "$msg" og-cli.out

# The message can come from stdin, the image goes to stdout
$og -k secret -d - "$img/cover.png" - < "$msg" > og-cli3.png
$og -q -k secret -r og-cli3.png og-cli.out
cmp "$msg" og-cli.out

# Filter mode keeps the format of the input
$og -k secret -d "$msg" < "$img/cover.webp" > og-cli.webp
$og -c og-cli.webp 2>&1 | grep WebP
$og -k secret -r < og-cli.webp > og-cli.out
cmp "$msg" og-cli.out

# Writing to stdout shows nothing, unless something is wrong
$og -k secret -d "$msg" "$img/cover.png" - 2> og-cli.err > /dev/null
test ! -s og-cli.err

# The capacity
$og -c "$img/cover.png" 2> og-cli.err
grep "capacity" og-cli.err
$og -c -d "$msg" "$img/cover.png" 2> og-cli.err
grep "fits" og-cli.err
$og -c "$img/cover.png" og-cli.jpg 2> og-cli.err
grep "og-cli.jpg *JPEG" og-cli.err
test ! -e og-cli.jpg
dd if=/dev/zero of=og-cli.big bs=1000 count=2 2> /dev/null
fails $og -c -d og-cli.big "$img/cover.png"
grep "does not fit" og-cli.err
fails $og -k key -d og-cli.big "$img/cover.png" og-cli.png
grep "hint:" og-cli.err
test ! -e og-cli.png

# What -c shows for a key fits, the header takes much of small images
for cover in cover-gray.png cover.png; do
	$og -c -k key "$img/$cover" 2> og-cli.err
	caps=$(sed -n 's/.*capacity \([0-9]*\) B, \([0-9]*\) B with -e.*/\1 \2/p' \
	    og-cli.err)
	ecc=""
	for cap in $caps; do
		if [ "$cap" -gt 0 ]; then
			yes outguess | head -c "$cap" > og-cli.fit
			$og -q -k key $ecc -d og-cli.fit "$img/$cover" og-cli.png
			$og -q -k key $ecc -r og-cli.png og-cli.out
			cmp og-cli.fit og-cli.out
			yes outguess | head -c "$((cap + 1))" > og-cli.fit
			fails $og -k key $ecc -d og-cli.fit "$img/$cover" og-cli.png
			grep "holds only $cap B" og-cli.err
		fi
		ecc=-e
	done
done
rm -f og-cli.png

# Quiet shows nothing, verbose shows the statistics
$og -q -k key -d "$msg" "$img/cover.png" og-cli.png 2> og-cli.err
test ! -s og-cli.err
$og -v -k key -d "$msg" "$img/cover.png" og-cli.png 2> og-cli.err
grep "Total bits changed" og-cli.err

# Usage errors
fails $og --frobnicate
grep "unknown option --frobnicate" og-cli.err
fails $og -k
grep "\-k needs a value" og-cli.err
fails $og --verbose -Zq
grep "unknown option -Z$" og-cli.err
fails $og --help=yes
grep "\--help does not take a value" og-cli.err
fails $og -k key -d "$msg" -p ninety "$img/cover.png" og-cli.jpg
fails $og -k key -d "$msg" "$img/cover.png" og-cli.png extra
fails $og -k key -K key2 -d "$msg" "$img/cover.png" og-cli.png
fails $og -k key -d - - og-cli.png < "$msg"
