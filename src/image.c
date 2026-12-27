/*
 * Raw images, and hiding data in the least significant bits of their
 * samples.  Every lossless format uses the latter.
 */

#include "config.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "outguess.h"
#include "ui.h"

#define LSB_THRES_MAX	0xf0
#define LSB_THRES_MIN	0x10

/* Allocates an image, the number of bits has to fit an int */
image *
image_new(int x, int y, int depth, int alpha)
{
	image *image;

	if (x <= 0 || y <= 0 || x > INT_MAX / 4 / depth / y)
		die("unsupported image size %d×%d", x, y);

	image = checkedcalloc(1, sizeof(*image));
	image->x = x;
	image->y = y;
	image->depth = depth;
	image->img = checkedmalloc((size_t)x * y * depth);
	if (alpha)
		image->alpha = checkedmalloc((size_t)x * y);

	return image;
}

void
image_free(image *image)
{
	if (image->bitmap != NULL) {
		bitmap_free(image->bitmap);
		free(image->bitmap);
	}
	free(image->img);
	free(image->alpha);
	free(image);
}

void
bitmap_free(bitmap *bitmap)
{
	free(bitmap->bitmap);
	free(bitmap->locked);
	free(bitmap->metalock);
	free(bitmap->detect);
	free(bitmap->data);
}

/* Copies a row as interleaved samples, followed by alpha if there is one */
void
image_get_row(const image *image, int y, uint8_t *row)
{
	const uint8_t *img = image->img + (size_t)y * image->x * image->depth;
	const uint8_t *alpha = image->alpha + (size_t)y * image->x;

	if (image->alpha == NULL) {
		memcpy(row, img, (size_t)image->x * image->depth);
		return;
	}

	for (int i = 0; i < image->x; i++) {
		for (int k = 0; k < image->depth; k++)
			*row++ = *img++;
		*row++ = alpha[i];
	}
}

void
image_set_row(image *image, int y, const uint8_t *row)
{
	uint8_t *img = image->img + (size_t)y * image->x * image->depth;
	uint8_t *alpha = image->alpha + (size_t)y * image->x;

	if (image->alpha == NULL) {
		memcpy(img, row, (size_t)image->x * image->depth);
		return;
	}

	for (int i = 0; i < image->x; i++) {
		for (int k = 0; k < image->depth; k++)
			*img++ = *row++;
		alpha[i] = *row++;
	}
}

/*
 * Adapts the image to what the destination format can store, before
 * the bits are extracted.
 */
void
image_convert(image *image, const handler *h)
{
	size_t pixels = (size_t)image->x * image->y;

	if (h->maxsize && (image->x > h->maxsize || image->y > h->maxsize))
		die("%s images can be at most %d×%d pixels", h->name,
		    h->maxsize, h->maxsize);

	if (image->alpha && !(h->caps & (image->depth == 1 ?
	    CAP_GRAY_ALPHA | CAP_ALPHA : CAP_ALPHA))) {
		ui_warn("%s has no transparency, it is removed", h->name);
		free(image->alpha);
		image->alpha = NULL;
	}

	/* Expand gray to RGB */
	if (image->depth == 1 && (!(h->caps & CAP_GRAY) ||
	    (image->alpha && !(h->caps & CAP_GRAY_ALPHA)))) {
		uint8_t *rgb = checkedmalloc(pixels * 3);

		for (size_t i = 0; i < pixels; i++)
			rgb[3 * i] = rgb[3 * i + 1] = rgb[3 * i + 2] =
			    image->img[i];
		free(image->img);
		image->img = rgb;
		image->depth = 3;
	}
}

void
lsb_init(const char *parameter)
{
	(void)parameter;
}

int
lsb_preserve(bitmap *bitmap, int off)
{
	if (off == -1)
		bitmap->preserve = lsb_preserve;

	return -1;
}

void
lsb_put_bitmap(image *image, bitmap *bitmap, int flags)
{
	uint8_t *img = image->img;

	for (int i = 0; i < bitmap->bits; i++) {
		if ((flags & STEG_MARK) && test_bit(bitmap->locked, i))
			img[i] = 255;
		img[i] = (img[i] & ~1) | test_bit(bitmap->bitmap, i);
	}
}

void
lsb_get_bitmap(bitmap *bitmap, image *image, int flags)
{
	const uint8_t *img = image->img;

	(void)flags;
	memset(bitmap, 0, sizeof(*bitmap));

	bitmap->bits = image->x * image->y * image->depth;
	bitmap->bytes = (bitmap->bits + 7) / 8;
	bitmap->bitmap = checkedcalloc(bitmap->bytes, 1);
	bitmap->locked = checkedcalloc(bitmap->bytes, 1);
	bitmap->metalock = checkedcalloc(bitmap->bytes, 1);
	bitmap->detect = checkedmalloc(bitmap->bits);
	bitmap->data = checkedmalloc(bitmap->bits * sizeof(*bitmap->data));

	for (int i = 0; i < bitmap->bits; i++) {
		/* Weight image modifications */
		if (img[i] >= LSB_THRES_MAX)
			bitmap->detect[i] = -1;
		else if (img[i] <= LSB_THRES_MIN)
			bitmap->detect[i] = 1;
		else
			bitmap->detect[i] = 0;

		bitmap->data[i] = img[i];
		write_bit(bitmap->bitmap, i, img[i]);
	}
}
