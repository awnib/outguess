/*
 * PNG images, see https://www.w3.org/TR/png/.  All PNG images can be
 * read: palettes are expanded to RGB, transparent colors to alpha and 16
 * bit samples reduced to 8 bit.  Of an animated PNG, the default image
 * is read.  Images are written with 8 bit samples, filtered like libpng
 * does.
 */

#include "config.h"

#include <stdlib.h>
#include <string.h>

#include "outguess.h"
#include "deflate.h"

#define PNG_SIGNATURE	"\x89PNG\r\n\x1a\n"
#define IDAT_SIZE	65536		/* largest IDAT chunk written */

/* Color types */
#define PNG_GRAY	0
#define PNG_RGB		2
#define PNG_PALETTE	3
#define PNG_GRAY_ALPHA	4
#define PNG_RGBA	6

/* Filter types */
#define FILTER_NONE	0
#define FILTER_SUB	1
#define FILTER_UP	2
#define FILTER_AVERAGE	3
#define FILTER_PAETH	4

/* The Adam7 passes: start and step in x and y */
static const int adam7[7][4] = {
	{ 0, 8, 0, 8 }, { 4, 8, 0, 8 }, { 0, 4, 4, 8 }, { 2, 4, 0, 4 },
	{ 0, 2, 2, 4 }, { 1, 2, 0, 2 }, { 0, 1, 1, 2 }
};

struct png {
	uint32_t x, y;
	int depth, type, interlace;
	int channels;			/* samples in a pixel of the file */
	int bpp;			/* bytes in a pixel, at least 1 */
	uint8_t palette[256][4];	/* RGBA */
	int plte;
	int trns;			/* a transparent color, or alpha */
	unsigned int trns_color[3];	/* in the palette */
	uint8_t *idat;
	size_t idat_len;
};

static int
paeth(int a, int b, int c)
{
	int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);

	if (pa <= pb && pa <= pc)
		return a;
	return pb <= pc ? b : c;
}

/* The prediction of a filter from the bytes left, above and above left */
static int
predict(int filter, int a, int b, int c)
{
	switch (filter) {
	case FILTER_SUB:
		return a;
	case FILTER_UP:
		return b;
	case FILTER_AVERAGE:
		return (a + b) / 2;
	case FILTER_PAETH:
		return paeth(a, b, c);
	}
	return 0;
}

/* Reverses the filter of a row of len bytes, prev is the row above */
static void
unfilter(int filter, uint8_t *row, const uint8_t *prev, size_t len, int bpp)
{
	if (filter > FILTER_PAETH)
		die("the file is damaged");
	for (size_t i = 0; i < len; i++)
		row[i] += predict(filter, i >= (size_t)bpp ? row[i - bpp] : 0,
		    prev[i], i >= (size_t)bpp ? prev[i - bpp] : 0);
}

/* The size of an Adam7 pass, or of the whole image, 0 if it is empty */
static const int *
pass_size(const struct png *png, int pass, uint32_t *w, uint32_t *h)
{
	static const int whole[4] = { 0, 1, 0, 1 };
	const int *a = png->interlace ? adam7[pass] : whole;

	*w = png->x > (uint32_t)a[0] ? (png->x - a[0] + a[1] - 1) / a[1] : 0;
	*h = png->y > (uint32_t)a[2] ? (png->y - a[2] + a[3] - 1) / a[3] : 0;
	return a;
}

static size_t
row_bytes(const struct png *png, uint32_t width)
{
	return ((size_t)width * png->channels * png->depth + 7) / 8;
}

/* A sample of a row in the file, of any bit depth */
static unsigned int
sample(const struct png *png, const uint8_t *row, size_t i)
{
	int d = png->depth;

	if (d == 16)
		return row[2 * i] << 8 | row[2 * i + 1];
	if (d == 8)
		return row[i];
	return row[i * d / 8] >> (8 - d - i * d % 8) & ((1 << d) - 1);
}

/* Like libpng, 16 bit samples are rounded and short ones scaled up */
static uint8_t
to8(const struct png *png, unsigned int v)
{
	switch (png->depth) {
	case 16:
		return (v * 255 + 32895) >> 16;
	case 8:
		return v;
	default:
		return v * 255 / ((1 << png->depth) - 1);
	}
}

/*
 * Converts width pixels of a row in the file into the image's samples
 * (gray, gray and alpha, RGB or RGBA) at every step-th pixel of out.
 */
static void
convert_row(const struct png *png, const image *image, const uint8_t *row,
    uint32_t width, uint8_t *out, int step)
{
	int n = image->depth + (image->alpha != NULL);

	for (uint32_t i = 0; i < width; i++, out += (size_t)n * step) {
		unsigned int v[4];
		int k;

		for (k = 0; k < png->channels; k++)
			v[k] = sample(png, row, (size_t)i * png->channels + k);

		if (png->type == PNG_PALETTE) {
			memcpy(out, png->palette[v[0]], n);
			continue;
		}
		for (k = 0; k < png->channels; k++)
			out[k] = to8(png, v[k]);
		if (png->trns)
			out[k] = memcmp(v, png->trns_color, k * sizeof(*v)) ?
			    255 : 0;
	}
}

static void
parse_ihdr(struct png *png, const uint8_t *p, uint32_t len)
{
	static const struct {
		int channels, depths;	/* depths as a bit mask */
	} types[7] = {
		[PNG_GRAY] = { 1, 1 << 1 | 1 << 2 | 1 << 4 | 1 << 8 | 1 << 16 },
		[PNG_RGB] = { 3, 1 << 8 | 1 << 16 },
		[PNG_PALETTE] = { 1, 1 << 1 | 1 << 2 | 1 << 4 | 1 << 8 },
		[PNG_GRAY_ALPHA] = { 2, 1 << 8 | 1 << 16 },
		[PNG_RGBA] = { 4, 1 << 8 | 1 << 16 },
	};

	if (len != 13)
		die("the file is damaged");
	png->x = get_be32(p);
	png->y = get_be32(p + 4);
	png->depth = p[8];
	png->type = p[9];
	png->interlace = p[12];
	if (png->type > PNG_RGBA || types[png->type].channels == 0 ||
	    png->depth > 16 || !(types[png->type].depths & 1 << png->depth) ||
	    p[10] != 0 || p[11] != 0 || png->interlace > 1)
		die("the file is damaged");
	if (png->x == 0 || png->y == 0 || png->x > INT32_MAX ||
	    png->y > INT32_MAX)
		die("unsupported image size %lu×%lu",
		    (unsigned long)png->x, (unsigned long)png->y);

	png->channels = types[png->type].channels;
	png->bpp = (png->channels * png->depth + 7) / 8;
}

static void
parse_trns(struct png *png, const uint8_t *p, uint32_t len)
{
	switch (png->type) {
	case PNG_PALETTE:
		for (uint32_t i = 0; i < len && i < 256; i++)
			png->palette[i][3] = p[i];
		png->trns = 1;
		break;
	case PNG_GRAY:
	case PNG_RGB:
		if (len != 2u * png->channels)
			return;
		/* Like libpng, bits above the bit depth are masked off */
		for (int k = 0; k < png->channels; k++)
			png->trns_color[k] = (p[2 * k] << 8 | p[2 * k + 1]) &
			    ((1u << png->depth) - 1);
		png->trns = 1;
		break;
	}
}

/* Reads the chunks up to the image data */
static void
parse_chunks(struct png *png, const uint8_t *buf, size_t len)
{
	size_t off = 8, idat_size = 0;
	int ihdr = 0, idat = 0;

	if (len < off)
		die("the file is truncated");
	for (int k = 0; k < 256; k++) {
		memset(png->palette[k], 0, 3);
		png->palette[k][3] = 255;
	}

	for (;;) {
		const uint8_t *p = buf + off + 8;
		uint32_t n;
		char type[5];
		int critical, crc_ok;

		if (len - off < 12) {
			if (idat)
				break;
			die("the file is truncated");
		}
		n = get_be32(buf + off);
		memcpy(type, buf + off + 4, 4);
		type[4] = '\0';
		/* The image data ends with the first other chunk */
		if (idat && strcmp(type, "IDAT"))
			break;
		if (n > INT32_MAX)
			die("the file is damaged");
		if (len - off - 12 < n)
			die("the file is truncated");
		critical = !(type[0] & 0x20);
		crc_ok = crc32_update(0, buf + off + 4, n + 4) ==
		    get_be32(p + n);
		off += 12 + (size_t)n;

		if (!ihdr && strcmp(type, "IHDR"))
			die("the file is damaged");
		if (critical && !crc_ok)
			die("the file is damaged, a CRC does not match");
		if (!crc_ok)
			continue;

		if (!strcmp(type, "IHDR")) {
			if (ihdr++)
				die("the file is damaged");
			parse_ihdr(png, p, n);
		} else if (!strcmp(type, "PLTE")) {
			/* Other images need no palette, libpng ignores it */
			if (png->type != PNG_PALETTE)
				continue;
			if (n % 3 != 0 || n > 3 * 256)
				die("the file is damaged");
			for (uint32_t i = 0; i < n / 3; i++)
				memcpy(png->palette[i], p + 3 * i, 3);
			png->plte = 1;
		} else if (!strcmp(type, "tRNS"))
			parse_trns(png, p, n);
		else if (!strcmp(type, "IDAT")) {
			if (png->type == PNG_PALETTE && !png->plte)
				die("the file is damaged, it has no palette");
			if (png->idat_len + n > idat_size) {
				idat_size = 2 * (png->idat_len + n);
				png->idat = checkedrealloc(png->idat,
				    idat_size);
			}
			if (n > 0)
				memcpy(png->idat + png->idat_len, p, n);
			png->idat_len += n;
			idat = 1;
		} else if (!strcmp(type, "IEND"))
			break;
		else if (critical)
			die("the file has an unknown chunk %s", type);
	}

	if (!idat)
		die("the file has no image data");
}

static image *
read_png(const uint8_t *buf, size_t len)
{
	struct png png = { 0 };
	image *image;
	size_t size = 0, got, row, out_row;
	uint8_t *data, *p, *line, *zero;
	int n;

	parse_chunks(&png, buf, len);
	/* Before allocating the image, a pixel takes at least a bit */
	if ((uint64_t)png.x * png.y / 8 / 1032 > png.idat_len + 64)
		die("the file is truncated");
	image = image_new(png.x, png.y,
	    png.type == PNG_GRAY || png.type == PNG_GRAY_ALPHA ? 1 : 3,
	    png.type == PNG_GRAY_ALPHA || png.type == PNG_RGBA || png.trns);

	/* All passes, each row with its filter byte */
	for (int pass = 0; pass < (png.interlace ? 7 : 1); pass++) {
		uint32_t w, h;

		pass_size(&png, pass, &w, &h);
		if (w > 0)
			size += (1 + row_bytes(&png, w)) * h;
	}
	/* Deflate can not compress better than 1032:1 */
	if (size / 1032 > png.idat_len + 64)
		die("the file is truncated");

	data = checkedmalloc(size);
	got = size;
	if (zlib_inflate(png.idat, png.idat_len, data, &got) < 0)
		die("the file is damaged");
	if (got < size)
		die("the file is truncated");
	free(png.idat);

	n = image->depth + (image->alpha != NULL);
	out_row = (size_t)image->x * n;
	line = checkedmalloc(out_row * (png.interlace ? image->y : 1));
	zero = checkedcalloc(row_bytes(&png, png.x) + 1, 1);
	p = data;
	for (int pass = 0; pass < (png.interlace ? 7 : 1); pass++) {
		const uint8_t *prev = zero + 1;
		uint32_t w, h;
		const int *a = pass_size(&png, pass, &w, &h);

		if (w == 0 || h == 0)
			continue;
		row = row_bytes(&png, w);
		for (uint32_t j = a[2]; j < png.y; j += a[3]) {
			unfilter(p[0], p + 1, prev, row, png.bpp);
			if (png.interlace)
				convert_row(&png, image, p + 1, w, line +
				    j * out_row + (size_t)a[0] * n, a[1]);
			else {
				convert_row(&png, image, p + 1, w, line, 1);
				image_set_row(image, j, line);
			}
			prev = p + 1;
			p += 1 + row;
		}
	}
	if (png.interlace)
		for (uint32_t j = 0; j < png.y; j++)
			image_set_row(image, j, line + j * out_row);

	free(zero);
	free(line);
	free(data);
	return image;
}

static void
write_chunk(FILE *fout, const char *type, const uint8_t *data, size_t len)
{
	uint8_t hdr[8], crc[4];

	put_be32(hdr, len);
	memcpy(hdr + 4, type, 4);
	put_be32(crc, crc32_update(crc32_update(0, hdr + 4, 4), data, len));
	fwrite(hdr, 1, sizeof(hdr), fout);
	if (len > 0)		/* IEND has no data, not even a pointer */
		fwrite(data, 1, len, fout);
	fwrite(crc, 1, sizeof(crc), fout);
}

/*
 * Filters a row with each filter and keeps the one with the smallest sum
 * of absolute differences, like libpng.
 */
static void
filter_row(uint8_t *out, const uint8_t *row, const uint8_t *prev, size_t len,
    int bpp, uint8_t *try)
{
	uint64_t best = UINT64_MAX;

	for (int f = FILTER_NONE; f <= FILTER_PAETH; f++) {
		uint64_t sum = 0;

		for (size_t i = 0; i < len; i++) {
			int a = i >= (size_t)bpp ? row[i - bpp] : 0;
			int c = i >= (size_t)bpp ? prev[i - bpp] : 0;
			try[i] = row[i] - predict(f, a, prev[i], c);
			sum += try[i] < 128 ? try[i] : 256 - try[i];
		}
		if (sum < best) {
			best = sum;
			out[0] = f;
			memcpy(out + 1, try, len);
		}
	}
}

static void
write_png(FILE *fout, image *image)
{
	static const uint8_t types[] = {
		0, PNG_GRAY, PNG_GRAY_ALPHA, PNG_RGB, PNG_RGBA
	};
	int channels = image->depth + (image->alpha != NULL);
	size_t row = (size_t)image->x * channels, zlen;
	uint8_t ihdr[13], *rows, *filtered, *z;

	put_be32(ihdr, image->x);
	put_be32(ihdr + 4, image->y);
	ihdr[8] = 8;
	ihdr[9] = types[channels];
	ihdr[10] = ihdr[11] = ihdr[12] = 0;

	/* Two rows, the one above starts as zeros, and a scratch row */
	rows = checkedcalloc(3, row);
	filtered = checkedmalloc((row + 1) * image->y);
	for (int j = 0; j < image->y; j++) {
		uint8_t *cur = rows + (j % 2) * row;

		image_get_row(image, j, cur);
		filter_row(filtered + (row + 1) * j, cur,
		    rows + (j % 2 == 0) * row, row, channels, rows + 2 * row);
	}
	free(rows);
	z = zlib_deflate(filtered, (row + 1) * image->y, &zlen);
	free(filtered);

	fwrite(PNG_SIGNATURE, 1, 8, fout);
	write_chunk(fout, "IHDR", ihdr, sizeof(ihdr));
	for (size_t off = 0; off < zlen; off += IDAT_SIZE)
		write_chunk(fout, "IDAT", z + off,
		    zlen - off < IDAT_SIZE ? zlen - off : IDAT_SIZE);
	write_chunk(fout, "IEND", NULL, 0);
	free(z);
}

static int
detect_png(const uint8_t *buf, size_t len)
{
	return len >= 8 && !memcmp(buf, PNG_SIGNATURE, 8);
}

const handler png_handler = {
	"PNG", { "png", NULL },
	CAP_GRAY | CAP_ALPHA | CAP_GRAY_ALPHA, 0,
	detect_png, read_png, write_png,
	lsb_init, lsb_get_bitmap, lsb_put_bitmap, lsb_preserve,
};
