#!/bin/sh

# Embeds a message in every supported format and retrieves it again.

set -e
og=../src/outguess
src=${srcdir:-.}

for ext in jpg png; do
	for ecc in "" -e; do
		echo "Embedding and extracting a message in $ext $ecc"
		$og -k "secret-key-001" $ecc -d "$src/message.txt" \
		    "$src/test.$ext" "og-embed$ecc.$ext"
		$og -k "secret-key-001" $ecc -r "og-embed$ecc.$ext" "og-embed$ecc.out"
		cmp "$src/message.txt" "og-embed$ecc.out"
	done
done

echo "Using outguess as a PNG filter"
$og -k "secret-key-001" -d "$src/message.txt" < "$src/test.png" > og-embed.png
$og -k "secret-key-001" -r < og-embed.png > og-embed.out
cmp "$src/message.txt" og-embed.out
