#ifndef OUTGUESS_H
#define OUTGUESS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MAX_SEEK	1024	/* maximum number of pixels for foil stats */

#define STEG_EMBED	0x01
#define STEG_MARK	0x02
#define STEG_ERROR	0x08
#define STEG_RETRIEVE	0x10

/*
 * The generic bitmap structure.  An object is passed in and an object
 * dependant function extracts all bits that can be modified to embed
 * data into a bitmap structure.  This allows the embedding be independant
 * of the carrier data.
 */
typedef struct bitmap {
	uint8_t *bitmap;	/* the bitmap */
	uint8_t *locked;	/* bits that may not be modified */
	uint8_t *metalock;	/* bits that have been used for foil */
	int8_t *detect;		/* relative detectability of changes */
	int16_t *data;		/* data associated with the bit */
	int bytes;		/* allocated bytes */
	int bits;		/* number of bits in here */

				/* function to call for preserve stats */
	int (*preserve)(struct bitmap *, int);
	size_t maxcorrect;	/* correctable message bits, 0 if unknown */
} bitmap;

/*
 * This is our raw data object, also used to create JPG or other
 * encoded output.  Data is only hidden in the samples, never in alpha.
 */
typedef struct image {
	int x, y, depth;	/* depth is 1 for gray and 3 for RGB */
	uint8_t *img;		/* x * y * depth samples */
	uint8_t *alpha;		/* x * y opacity values, NULL if opaque */
	bitmap *bitmap;		/* bits found while decoding, if any */
} image;

/* What a format can store besides 8 bit RGB */
#define CAP_GRAY	0x01	/* gray samples */
#define CAP_ALPHA	0x02	/* RGB with alpha */
#define CAP_GRAY_ALPHA	0x04	/* gray with alpha */

/*
 * A data specific handler extracts the redundant bits and writes them back.
 * Input formats are detected by their content, output formats by the
 * extension of the file name.
 */
typedef struct handler {
	const char *name;
	const char *extensions[5];	/* NULL terminated */
	int caps;
	int maxsize;			/* largest width and height, or 0 */
	int (*detect)(const uint8_t *, size_t);
	image *(*read)(const uint8_t *, size_t);
	void (*write)(FILE *, image *);
	void (*init)(const char *);
	void (*get_bitmap)(bitmap *, image *, int);
	void (*put_bitmap)(image *, bitmap *, int);
	int (*preserve)(bitmap *, int);
} handler;

extern const handler jpg_handler, png_handler, webp_handler;

extern int steg_stat;			/* level of statistics output */
extern int steg_foil, steg_foilfail;	/* statistics for foiling */

static inline int
test_bit(const uint8_t *map, int bit)
{
	return map[bit / 8] >> (bit % 8) & 1;
}

static inline void
write_bit(uint8_t *map, int bit, int val)
{
	map[bit / 8] = (map[bit / 8] & ~(1 << bit % 8)) | (val & 1) << bit % 8;
}

static inline uint32_t
get_le16(const uint8_t *p)
{
	return p[0] | p[1] << 8;
}

static inline uint32_t
get_le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline uint32_t
get_be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static inline void
put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

static inline void
put_be32(uint8_t *p, uint32_t v)
{
	p[0] = v >> 24;
	p[1] = v >> 16;
	p[2] = v >> 8;
	p[3] = v;
}

#if defined(__GNUC__)
__attribute__((noreturn, format(printf, 1, 2)))
#endif
void die(const char *, ...);
#if defined(__GNUC__)
__attribute__((noreturn, format(printf, 2, 3)))
#endif
void die_hint(const char *, const char *, ...);

void *checkedmalloc(size_t);
void *checkedcalloc(size_t, size_t);
void *checkedrealloc(void *, size_t);

/* image.c */
image *image_new(int x, int y, int depth, int alpha);
void image_free(image *);
void image_get_row(const image *, int y, uint8_t *);
void image_set_row(image *, int y, const uint8_t *);
void image_convert(image *, const handler *);
void bitmap_free(bitmap *);

/* Hiding in the least significant bits of the samples */
void lsb_init(const char *);
void lsb_get_bitmap(bitmap *, image *, int);
void lsb_put_bitmap(image *, bitmap *, int);
int lsb_preserve(bitmap *, int);

/* format.c */
const handler *format_detect(const uint8_t *, size_t);
const handler *format_for_name(const char *);
const char *format_list(void);

#endif /* OUTGUESS_H */
