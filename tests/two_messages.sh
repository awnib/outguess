#!/bin/sh
#
# Embeds two messages, the second one with error correction.

set -e
og=../src/outguess
src=${srcdir:-.}

echo "This is the second message." > og-two.msg
$og -k one -d "$src/message.txt" -K two -D og-two.msg -E -x 10 \
    "$src/test.jpg" og-two.jpg

$og -k one -r og-two.jpg og-two1.out
cmp "$src/message.txt" og-two1.out

$og -k two -e -r og-two.jpg og-two2.out
cmp og-two.msg og-two2.out
