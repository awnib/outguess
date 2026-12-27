#!/usr/bin/env python3
"""
Writes the test images with other encoders than the ones in OutGuess:
Pillow and ImageMagick.  The images are in git,
this script only documents how they were made.

All covers have the same pixels as cover.png (RGB), cover-gray.png (gray)
or cover-pal.png (few colors), so hiding the same
message in them with the same key must give the same result, see
../formats.sh.
"""

import os
import subprocess
import sys

from PIL import Image

SIZE = 32


def alpha_values():
    return bytes((x * 9 + y * 7) % 256 for y in range(SIZE) for x in range(SIZE))


def magick(*args):
    subprocess.run(["convert"] + list(args), check=True)


def main():
    os.chdir(os.path.dirname(os.path.abspath(sys.argv[0])))

    src = Image.open("../test.png").convert("RGB")
    rgb_im = src.crop((60, 40, 60 + SIZE, 40 + SIZE))
    gray_im = rgb_im.convert("L")
    pal_im = rgb_im.quantize(colors=16, dither=Image.Dither.NONE)
    rgb = rgb_im.tobytes()
    alpha = alpha_values()
    rgba_im = Image.frombytes("RGBA", (SIZE, SIZE), b"".join(
        rgb[3 * i:3 * i + 3] + alpha[i:i + 1] for i in range(SIZE * SIZE)))
    la_im = Image.merge("LA", (gray_im, Image.frombytes("L", (SIZE, SIZE),
                                                         alpha)))

    # PNG
    rgb_im.save("cover.png")
    rgba_im.save("cover-rgba.png")
    gray_im.save("cover-gray.png")
    la_im.save("cover-graya.png")
    pal_im.save("cover-pal.png")
    magick("cover.png", "-interlace", "PNG", "cover-adam7.png")
    magick("cover.png", "-depth", "16", "PNG48:cover-16.png")
    magick("cover-gray.png", "-depth", "16", "-define", "png:bit-depth=16",
           "-define", "png:color-type=0", "PNG:cover-gray16.png")
    rgb_im.save("cover-trns.png", transparency=rgb_im.getpixel((0, 0)))
    pal_im.save("cover-pal-trns.png", transparency=bytes((0, 128, 255)))

    # WebP
    rgb_im.save("cover.webp", lossless=True)
    rgba_im.save("cover-rgba.webp", lossless=True, exact=True)
    rgb_im.save("cover-lossy.webp", quality=80)

    # JPEG
    rgb_im.save("cover-progressive.jpg", quality=90, progressive=True)


if __name__ == "__main__":
    main()
