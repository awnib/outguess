#!/bin/sh

# This is a test for the seek_script

set -e
src=$(cd "${srcdir:-.}" && pwd)
OUTGUESS=$(cd ../src && pwd)/outguess
MESSAGE=$src/message.txt
export OUTGUESS MESSAGE

rm -rf seek.tmp
mkdir seek.tmp
cd seek.tmp
cp "$src/test.jpg" a.jpg
cp "$src/test.jpg" b.jpg

sh "$src/../src/seek_script" -k secret | tee seek.log
grep "^Best data object was a.jpg" seek.log

$OUTGUESS -k secret -r out.jpg seek.out
cmp "$MESSAGE" seek.out
