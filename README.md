# OutGuess

#### A universal steganographic tool

## What is OutGuess?

Outguess is a universal steganographic tool that allows the insertion of hidden
information into the redundant bits of data sources. The nature of the data
source is irrelevant to the core of outguess. The program relies on data
specific handlers that will extract redundant bits and write them back after
modification. Currently JPEG, PNG and WebP are supported, although outguess could use any kind of
data, as long as a handler were provided.

Steganography is the art and science of hiding that communication is happening.
Classical steganography systems depend on keeping the encoding system secret,
but modern steganography are detectable only if secret information is known,
e.g. a secret key. Because of their invasive nature steganography systems leave
detectable traces within a medium's characteristics. This allows an
eavesdropper to detect media that has been modified, revealing that secret
communication is taking place. Although the secrecy of the information is not
degraded, its hidden nature is revealed, defeating the main purpose of
Steganography.

For JPEG images, OutGuess preserves statistics based on frequency counts. As a
result, no known statistical test is able to detect the presence of
steganographic content. Before embedding data into an image, the OutGuess
system can determine the maximum message size that can be hidden while still
being able to maintain statistics based on frequency counts.

OutGuess uses a generic iterator object to select which bits in the data should
be modified. A seed can be used to modify the behavior of the iterator. It is
embedded in the data along with the rest of the message. By altering the seed,
OutGuess tries to find a sequence of bits that minimizes the number of changes
in the data that have to be made.

## Usage

```
$ outguess -d snark.bz2 dscf0001.jpg out.jpg
key for snark.bz2:
repeat the key:
  dscf0001.jpg  JPEG · 1600×1200 · RGB · capacity 7.1 KiB
  snark.bz2     1.8 KiB · 26% of capacity
✓ out.jpg       144.0 KiB · 10974 bits changed (7.0%)

$ outguess -r out.jpg snark.out
key:
  out.jpg    JPEG · 1600×1200 · RGB
✓ snark.out  1.8 KiB revealed
```

OutGuess asks for the key on a terminal, `-k` gives it on the command line.
While it searches for the best embedding, a progress line shows how far it
got. `-c` shows how much an image can hold without writing anything, with
`-k` exactly for that key, which matters in small images. `-v` shows
detailed statistics about the embedding, and `-q` only errors. Without an
output file, a revealed message is written to stdout. `outguess --help`
lists all options.

The input format is recognized by its content, the output format follows the
file extension, so a message can be hidden in a JPEG photo that is written as
PNG:

| Format | Read | Written | Notes |
|--------|------|---------|-------|
| JPEG   | gray, RGB, CMYK | gray, RGB | data goes into the DCT coefficients, `-p` sets the quality |
| PNG    | all | gray, RGB, with alpha | |
| WebP   | lossy and lossless | lossless | |

Data is hidden in the color or gray samples, never in the alpha channel.
Without file names, or with `-`, OutGuess reads the image from stdin and
writes to stdout in the same format. Colors follow `NO_COLOR` and
`FORCE_COLOR`.

The simple example script `seek_script` uses OutGuess to select an image that
fits the data we want to hide the best, yielding the lowest number of changed
bits. Because we do not care about the actual content of the cover data we
send, this is a very viable approach.

Additionally, OutGuess allows to hide multiple messages in the data. Thus, it
also provides plausible deniability. It keeps track of the bits that have been
modified previously and locks them. A `(23,12,7)` Golay code is used for error
correction to tolerate collisions on locked bits. Artificial errors are
introduced to avoid modifying bits that have a high bias.

Currently OutGuess can insert only two different messages. This is an
experimental feature.

## Building

OutGuess needs only a C99 compiler and the GNU autotools, every format is
built in without other libraries. On Debian and Ubuntu:

```
sudo apt install build-essential autoconf automake
```

Then:

```
./autogen.sh
./configure
make
make check
make install
```

Besides `outguess` and `seek_script`, this installs `outguess-extract`, which
writes the redundant bits of an image to a file, and `outguess-histogram`,
which prints statistics about such a file.

## Embedded modified JPEG library

OutGuess needs a modified version of the JPEG library, version 6b of the
Independent JPEG Group.  The modification hands every DCT coefficient to
`steg_use_bit()` in `src/jpg.c`, see `jcdctmgr.c` and `jdcoefct.c`.  Only
the parts that OutGuess uses are left, its configuration is resolved in
`jmorecfg.h` for a C99 compiler.

## Built-in image formats

The other formats are read and written by OutGuess itself, without libraries:

* `src/deflate.c` compresses and decompresses the zlib streams of PNG
  images,
* `src/png.c` reads all PNG images, interlaced ones too, and writes 8 bit gray,
  RGB and either with alpha.