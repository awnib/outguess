/*
 * WebP images, without a library.  Lossy and lossless images can be read,
 * but they are always written lossless, so that the hidden bits survive.
 * The decoders follow libwebp, the pixels are exactly those that its
 * WebPDecodeRGB() and WebPDecodeRGBA() return.
 *
 * The tables, the lossy decoder, its loop filter and the conversion
 * to RGB are adapted from libwebp.
 */

#include "config.h"

#include <stdlib.h>
#include <string.h>

#include "outguess.h"
#include "deflate.h"

#define WEBP_MAX_SIZE	16383

#define CHUNK_MAX	(UINT32_MAX - 9)	/* largest chunk payload */
#define FLAG_ALPHA	0x10			/* VP8X flags */
#define FLAG_ANIMATION	0x02

#define DAMAGED()	die("the file is damaged")
#define TRUNCATED()	die("the file is truncated")

static inline uint32_t
get_le24(const uint8_t *p)
{
	return p[0] | p[1] << 8 | (uint32_t)p[2] << 16;
}

/*
 * The lossless format, VP8L.  See "WebP Lossless Bitstream
 * Specification", RFC 9649.
 */

#define NUM_LITERALS	256
#define NUM_LENGTHS	24
#define NUM_DISTANCES	40
#define CACHE_MAX_BITS	11
#define MAX_ALPHABET	(NUM_LITERALS + NUM_LENGTHS + (1 << CACHE_MAX_BITS))
#define MAX_LENGTH	15		/* of a prefix code */
#define HUFF_ROOT	8		/* bits of the first level tables */

/* The prefix codes of a group, in this order */
#define GREEN		0
#define RED		1
#define BLUE		2
#define ALPHA		3
#define DIST		4

/* The transforms */
#define PREDICTOR	0
#define CROSS_COLOR	1
#define SUBTRACT_GREEN	2
#define COLOR_INDEXING	3

#define SUBSAMPLE(size, bits)	(((size) + (1 << (bits)) - 1) >> (bits))
#define COLOR_HASH(argb, bits)	((uint32_t)((argb) * 0x1e35a7bdu) >> \
				    (32 - (bits)))

static const uint8_t code_length_order[19] = {
	17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
};

/* Distance codes for the closest pixels, from libwebp */
static const uint8_t code_to_plane[120] = {
	0x18, 0x07, 0x17, 0x19, 0x28, 0x06, 0x27, 0x29, 0x16, 0x1a,
	0x26, 0x2a, 0x38, 0x05, 0x37, 0x39, 0x15, 0x1b, 0x36, 0x3a,
	0x25, 0x2b, 0x48, 0x04, 0x47, 0x49, 0x14, 0x1c, 0x35, 0x3b,
	0x46, 0x4a, 0x24, 0x2c, 0x58, 0x45, 0x4b, 0x34, 0x3c, 0x03,
	0x57, 0x59, 0x13, 0x1d, 0x56, 0x5a, 0x23, 0x2d, 0x44, 0x4c,
	0x55, 0x5b, 0x33, 0x3d, 0x68, 0x02, 0x67, 0x69, 0x12, 0x1e,
	0x66, 0x6a, 0x22, 0x2e, 0x54, 0x5c, 0x43, 0x4d, 0x65, 0x6b,
	0x32, 0x3e, 0x78, 0x01, 0x77, 0x79, 0x53, 0x5d, 0x11, 0x1f,
	0x64, 0x6c, 0x42, 0x4e, 0x76, 0x7a, 0x21, 0x2f, 0x75, 0x7b,
	0x31, 0x3f, 0x63, 0x6d, 0x52, 0x5e, 0x00, 0x74, 0x7c, 0x41,
	0x4f, 0x10, 0x20, 0x62, 0x6e, 0x30, 0x73, 0x7d, 0x51, 0x5f,
	0x40, 0x72, 0x7e, 0x61, 0x6f, 0x50, 0x71, 0x7f, 0x60, 0x70
};

static void
lbits_check(const struct bitreader *br)
{
	if (bits_overrun(br))
		TRUNCATED();
}

/* libwebp always has a window of 64 bits */
static void
lbits_init(struct bitreader *br, const uint8_t *buf, size_t len)
{
	bits_init(br, buf, len, len < 8 ? 64 : (uint64_t)len * 8);
}

/*
 * Prefix codes are decoded with two level tables, like in libwebp.  An
 * entry of the first level points to a second level table if it has
 * more bits than the first level.
 */
struct hcode {
	uint8_t bits;		/* length of the code or of the table */
	uint16_t value;		/* symbol, or offset of the table */
};

struct htree {
	uint32_t table;		/* offset in the tables of the stream */
	int root;		/* bits of the first level */
};

/* The prefix codes of an image stream */
struct hcodes {
	struct hcode *table;
	size_t used, size;
	struct htree (*groups)[5];
	int ngroups;
	uint32_t *meta;		/* group of each tile, or NULL */
	int meta_bits, meta_xsize;
	int cache_bits;
};

/* The key after a code of len bits, keys are bit reversed codes */
static uint32_t
next_key(uint32_t key, int len)
{
	uint32_t step = 1u << (len - 1);

	while (key & step)
		step >>= 1;
	return step ? (key & (step - 1)) + step : key;
}

static void
replicate(struct hcode *table, int step, int end, struct hcode code)
{
	do {
		end -= step;
		table[end] = code;
	} while (end > 0);
}

/* Width of the next second level table */
static int
next_table_bits(const int *count, int len, int root)
{
	int left = 1 << (len - root);

	while (len < MAX_LENGTH) {
		left -= count[len];
		if (left <= 0)
			break;
		len++;
		left <<= 1;
	}
	return len - root;
}

/*
 * Builds the table of a code from its lengths, as libwebp does, or only
 * computes its size without a table.  Returns 0 if the code is not
 * complete, a single symbol is a code of no bits.
 */
static int
huff_build(struct hcode *root_table, int root, const uint8_t *lengths,
    int n, uint16_t *sorted)
{
	struct hcode *table = root_table, code;
	int count[MAX_LENGTH + 1] = { 0 }, offset[MAX_LENGTH + 1];
	int total = 1 << root, table_bits = root, table_size = 1 << root;
	int num_nodes = 1, num_open = 1, len, step, sym;
	uint32_t key = 0, low = UINT32_MAX, mask = total - 1;

	for (sym = 0; sym < n; sym++)
		count[lengths[sym]]++;
	if (count[0] == n)
		return 0;

	offset[1] = 0;
	for (len = 1; len < MAX_LENGTH; len++) {
		if (count[len] > 1 << len)
			return 0;
		offset[len + 1] = offset[len] + count[len];
	}
	for (sym = 0; sym < n; sym++)
		if (lengths[sym] > 0)
			sorted[offset[lengths[sym]]++] = sym;

	if (offset[MAX_LENGTH] == 1) {
		code.bits = 0;
		code.value = sorted[0];
		if (root_table != NULL)
			replicate(table, 1, total, code);
		return total;
	}

	sym = 0;
	for (len = 1, step = 2; len <= root; len++, step <<= 1) {
		num_open <<= 1;
		num_nodes += num_open;
		num_open -= count[len];
		if (num_open < 0)
			return 0;
		if (root_table == NULL)
			continue;
		for (; count[len] > 0; count[len]--) {
			code.bits = len;
			code.value = sorted[sym++];
			replicate(&table[key], step, table_size, code);
			key = next_key(key, len);
		}
	}

	for (len = root + 1, step = 2; len <= MAX_LENGTH;
	    len++, step <<= 1) {
		num_open <<= 1;
		num_nodes += num_open;
		num_open -= count[len];
		if (num_open < 0)
			return 0;
		for (; count[len] > 0; count[len]--) {
			if ((key & mask) != low) {
				if (root_table != NULL)
					table += table_size;
				table_bits = next_table_bits(count, len, root);
				table_size = 1 << table_bits;
				total += table_size;
				low = key & mask;
				if (root_table != NULL) {
					root_table[low].bits = table_bits + root;
					root_table[low].value =
					    (table - root_table) - low;
				}
			}
			if (root_table != NULL) {
				code.bits = len - root;
				code.value = sorted[sym++];
				replicate(&table[key >> root], step,
				    table_size, code);
			}
			key = next_key(key, len);
		}
	}

	if (num_nodes != 2 * offset[MAX_LENGTH] - 1)
		return 0;
	return total;
}

static inline int
huff_read(struct bitreader *br, const struct hcode *table, int root)
{
	uint32_t v = bits_peek(br);
	const struct hcode *c = table + (v & ((1u << root) - 1));

	if (c->bits > root) {
		bits_skip(br, root);
		c += c->value + ((v >> root) & ((1u << (c->bits - root)) - 1));
	}
	bits_skip(br, c->bits);
	return c->value;
}

/* Sizes the first level to the longest code, a single symbol has none */
static int
huff_root(const uint8_t *lengths, int n)
{
	int nsym = 0, max = 0;

	for (int i = 0; i < n; i++)
		if (lengths[i] > 0) {
			nsym++;
			if (lengths[i] > max)
				max = lengths[i];
		}
	if (nsym == 1)
		return 0;
	return max < HUFF_ROOT ? max : HUFF_ROOT;
}

/* Code lengths coded with a prefix code themselves */
static void
read_lengths(struct bitreader *br, uint8_t *lengths, int alphabet)
{
	static const uint8_t extra[3] = { 2, 3, 7 }, offset[3] = { 3, 3, 11 };
	uint8_t cl[19] = { 0 };
	uint16_t sorted[19];
	struct hcode table[1 << 7];
	int n = bits_get(br, 4) + 4, max, sym = 0, prev = 8, root;

	for (int i = 0; i < n; i++)
		cl[code_length_order[i]] = bits_get(br, 3);
	root = huff_root(cl, 19);
	if (huff_build(table, root, cl, 19, sorted) == 0)
		DAMAGED();

	if (bits_get(br, 1)) {
		max = 2 + bits_get(br, 2 + 2 * bits_get(br, 3));
		if (max > alphabet)
			DAMAGED();
	} else
		max = alphabet;

	while (sym < alphabet && max-- > 0) {
		int len = huff_read(br, table, root), repeat;

		if (len < 16) {
			lengths[sym++] = len;
			if (len != 0)
				prev = len;
			continue;
		}
		repeat = bits_get(br, extra[len - 16]) + offset[len - 16];
		if (sym + repeat > alphabet)
			DAMAGED();
		memset(lengths + sym, len == 16 ? prev : 0, repeat);
		sym += repeat;
	}
}

/* Reads a prefix code, and adds its table to the stream's if wanted */
static void
read_code(struct bitreader *br, struct hcodes *h, int alphabet,
    struct htree *tree)
{
	uint8_t lengths[MAX_ALPHABET];
	uint16_t sorted[MAX_ALPHABET];
	int root, size;

	memset(lengths, 0, alphabet);
	if (bits_get(br, 1)) {
		/* One or two symbols */
		int two = bits_get(br, 1);
		int sym = bits_get(br, bits_get(br, 1) ? 8 : 1);

		if (sym < alphabet)
			lengths[sym] = 1;
		if (two && (sym = bits_get(br, 8)) < alphabet)
			lengths[sym] = 1;
	} else
		read_lengths(br, lengths, alphabet);
	lbits_check(br);

	root = huff_root(lengths, alphabet);
	if ((size = huff_build(NULL, root, lengths, alphabet, sorted)) == 0)
		DAMAGED();
	if (tree == NULL)
		return;
	if (h->size - h->used < (size_t)size) {
		h->size = 2 * h->size + size;
		h->table = checkedrealloc(h->table,
		    h->size * sizeof(*h->table));
	}
	huff_build(h->table + h->used, root, lengths, alphabet, sorted);
	tree->table = h->used;
	tree->root = root;
	h->used += size;
}

static void
free_codes(struct hcodes *h)
{
	free(h->table);
	free(h->groups);
	free(h->meta);
}

struct transform {
	int type, bits, xsize;
	uint32_t *data;
};

struct vp8l {
	struct bitreader br;
	struct transform transforms[4];
	int ntransforms, seen;
	int alpha;		/* of a lossy image */
};

static uint32_t *read_stream(struct vp8l *, int *, int, int);

/* The prefix codes of an image, with meta codes for the main image */
static void
read_codes(struct vp8l *d, struct hcodes *h, int xsize, int ysize,
    int level0)
{
	size_t tiles = 0;
	int ngroups = 1, nmax = 1, *map;

	if (level0 && bits_get(&d->br, 1)) {
		int mh;

		h->meta_bits = bits_get(&d->br, 3) + 2;
		h->meta_xsize = SUBSAMPLE(xsize, h->meta_bits);
		mh = SUBSAMPLE(ysize, h->meta_bits);
		h->meta = read_stream(d, &h->meta_xsize, mh, 0);
		tiles = (size_t)h->meta_xsize * mh;
		for (size_t i = 0; i < tiles; i++) {
			h->meta[i] = h->meta[i] >> 8 & 0xffff;
			if (h->meta[i] >= (uint32_t)nmax)
				nmax = h->meta[i] + 1;
		}
	}
	lbits_check(&d->br);

	/* Only the groups that are used get tables, but all are read */
	map = checkedmalloc(nmax * sizeof(*map));
	if (h->meta != NULL) {
		for (int i = 0; i < nmax; i++)
			map[i] = -1;
		ngroups = 0;
		for (size_t i = 0; i < tiles; i++) {
			if (map[h->meta[i]] < 0)
				map[h->meta[i]] = ngroups++;
			h->meta[i] = map[h->meta[i]];
		}
	} else
		map[0] = 0;
	h->groups = checkedcalloc(ngroups, sizeof(*h->groups));
	h->ngroups = ngroups;

	for (int i = 0; i < nmax; i++)
		for (int j = 0; j < 5; j++) {
			int alphabet = j == GREEN ? NUM_LITERALS + NUM_LENGTHS +
			    (h->cache_bits ? 1 << h->cache_bits : 0) :
			    j == DIST ? NUM_DISTANCES : NUM_LITERALS;

			read_code(&d->br, h, alphabet,
			    map[i] >= 0 ? &h->groups[map[i]][j] : NULL);
		}
	free(map);
}

/* Lengths and distances: a prefix and extra bits */
static int
copy_value(struct bitreader *br, int sym)
{
	int extra, offset;

	if (sym < 4)
		return sym + 1;
	extra = (sym - 2) >> 1;
	offset = (2 + (sym & 1)) << extra;
	return offset + bits_get(br, extra) + 1;
}

static size_t
plane_distance(int xsize, int code)
{
	int dist;

	if (code > 120)
		return code - 120;
	dist = (code_to_plane[code - 1] >> 4) * xsize + 8 -
	    (code_to_plane[code - 1] & 0xf);
	return dist >= 1 ? dist : 1;
}

/*
 * Alpha that only has a palette and no other colors is decoded by libwebp
 * in a way that lets the last pixel run past the end of the data.
 */
static int
alpha_8b(const struct vp8l *d, const struct hcodes *h)
{
	if (!d->alpha || d->ntransforms != 1 ||
	    d->transforms[0].type != COLOR_INDEXING || h->cache_bits)
		return 0;
	for (int i = 0; i < h->ngroups; i++)
		if (h->table[h->groups[i][RED].table].bits ||
		    h->table[h->groups[i][BLUE].table].bits ||
		    h->table[h->groups[i][ALPHA].table].bits)
			return 0;
	return 1;
}

static void
decode_pixels(struct vp8l *d, struct hcodes *h, uint32_t *data,
    int xsize, int ysize, int lenient)
{
	struct bitreader *br = &d->br;
	size_t pos = 0, end = (size_t)xsize * ysize, cached = 0;
	int x = 0, y = 0, ncache = h->cache_bits ? 1 << h->cache_bits : 0;
	uint32_t *cache = ncache ? checkedcalloc(ncache, sizeof(*cache)) :
	    NULL;
	const struct htree *g = h->groups[0];

#define SYMBOL(i)	huff_read(br, h->table + g[i].table, g[i].root)

	while (pos < end) {
		int code;

		if (h->meta != NULL)
			g = h->groups[h->meta[(y >> h->meta_bits) *
			    h->meta_xsize + (x >> h->meta_bits)]];
		code = SYMBOL(GREEN);
		if (code < NUM_LITERALS) {
			uint32_t r = SYMBOL(RED), b = SYMBOL(BLUE);

			data[pos++] = (uint32_t)SYMBOL(ALPHA) << 24 | r << 16 |
			    code << 8 | b;
			x++;
		} else if (code < NUM_LITERALS + NUM_LENGTHS) {
			size_t len = copy_value(br, code - NUM_LITERALS), dist;

			dist = plane_distance(xsize,
			    copy_value(br, SYMBOL(DIST)));
			if (!lenient)
				lbits_check(br);
			if (dist > pos || len > end - pos)
				DAMAGED();
			for (size_t i = 0; i < len; i++, pos++)
				data[pos] = data[pos - dist];
			x += len;
		} else {
			/* The cache holds all pixels before this one */
			for (; cached < pos; cached++)
				cache[COLOR_HASH(data[cached], h->cache_bits)] =
				    data[cached];
			data[pos++] = cache[code - NUM_LITERALS - NUM_LENGTHS];
			x++;
		}
		if (x >= xsize) {
			y += x / xsize;
			x %= xsize;
		}
		if (!lenient || pos < end)
			lbits_check(br);
	}
#undef SYMBOL

	free(cache);
}

/* Each byte is added separately */
static inline uint32_t
add_pixels(uint32_t a, uint32_t b)
{
	return (((a & 0xff00ff00u) + (b & 0xff00ff00u)) & 0xff00ff00u) |
	    (((a & 0x00ff00ffu) + (b & 0x00ff00ffu)) & 0x00ff00ffu);
}

static void
read_transform(struct vp8l *d, int *xsize, int ysize)
{
	struct transform *t;
	int type = bits_get(&d->br, 2), w, h, n;
	uint32_t *palette;

	if (d->seen & 1 << type)
		DAMAGED();
	d->seen |= 1 << type;
	t = &d->transforms[d->ntransforms++];
	t->type = type;
	t->xsize = *xsize;
	t->bits = 0;
	t->data = NULL;

	switch (type) {
	case PREDICTOR:
	case CROSS_COLOR:
		t->bits = bits_get(&d->br, 3) + 2;
		w = SUBSAMPLE(t->xsize, t->bits);
		h = SUBSAMPLE(ysize, t->bits);
		t->data = read_stream(d, &w, h, 0);
		break;
	case COLOR_INDEXING:
		/* Small palettes pack several pixels in one */
		n = bits_get(&d->br, 8) + 1;
		t->bits = n > 16 ? 0 : n > 4 ? 1 : n > 2 ? 2 : 3;
		*xsize = SUBSAMPLE(t->xsize, t->bits);
		w = n;
		palette = read_stream(d, &w, 1, 0);
		t->data = checkedcalloc(256, sizeof(*t->data));
		t->data[0] = palette[0];
		for (int i = 1; i < n; i++)
			t->data[i] = add_pixels(palette[i], t->data[i - 1]);
		free(palette);
		break;
	}
}

/*
 * An image stream: transforms for the main image, a color cache and
 * prefix codes, then the pixels.  The width changes with pixel packing.
 */
static uint32_t *
read_stream(struct vp8l *d, int *xsize, int ysize, int level0)
{
	struct hcodes h;
	uint32_t *data;

	memset(&h, 0, sizeof(h));
	if (level0)
		while (bits_get(&d->br, 1))
			read_transform(d, xsize, ysize);
	if (bits_get(&d->br, 1)) {
		h.cache_bits = bits_get(&d->br, 4);
		if (h.cache_bits < 1 || h.cache_bits > CACHE_MAX_BITS)
			DAMAGED();
	}
	read_codes(d, &h, *xsize, ysize, level0);

	data = checkedmalloc((size_t)*xsize * ysize * sizeof(*data));
	decode_pixels(d, &h, data, *xsize, ysize, level0 && alpha_8b(d, &h));
	free_codes(&h);

	return data;
}

static inline uint32_t
average2(uint32_t a, uint32_t b)
{
	return (((a ^ b) & 0xfefefefeu) >> 1) + (a & b);
}

static inline int
clip255(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static uint32_t
select_pixel(uint32_t a, uint32_t b, uint32_t c)
{
	int d = 0;

	for (int s = 0; s < 32; s += 8) {
		int ac = a >> s & 0xff, bc = b >> s & 0xff, cc = c >> s & 0xff;

		d += abs(bc - cc) - abs(ac - cc);
	}
	return d <= 0 ? a : b;
}

static uint32_t
add_sub_full(uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t v = 0;

	for (int s = 0; s < 32; s += 8)
		v |= (uint32_t)clip255((int)(a >> s & 0xff) +
		    (int)(b >> s & 0xff) - (int)(c >> s & 0xff)) << s;
	return v;
}

static uint32_t
add_sub_half(uint32_t a, uint32_t b, uint32_t c)
{
	uint32_t ave = average2(a, b), v = 0;

	for (int s = 0; s < 32; s += 8) {
		int x = ave >> s & 0xff;

		v |= (uint32_t)clip255(x + (x - (int)(c >> s & 0xff)) / 2) << s;
	}
	return v;
}

/* Predicts a pixel from its left one and the three above */
static uint32_t
predict(int mode, uint32_t left, const uint32_t *top)
{
	switch (mode) {
	case 1:
		return left;
	case 2:
		return top[0];
	case 3:
		return top[1];
	case 4:
		return top[-1];
	case 5:
		return average2(average2(left, top[1]), top[0]);
	case 6:
		return average2(left, top[-1]);
	case 7:
		return average2(left, top[0]);
	case 8:
		return average2(top[-1], top[0]);
	case 9:
		return average2(top[0], top[1]);
	case 10:
		return average2(average2(left, top[-1]),
		    average2(top[0], top[1]));
	case 11:
		return select_pixel(top[0], left, top[-1]);
	case 12:
		return add_sub_full(left, top[0], top[-1]);
	case 13:
		return add_sub_half(left, top[0], top[-1]);
	default:
		/* 14 and 15 are black too in libwebp */
		return 0xff000000u;
	}
}

static inline int
color_delta(int8_t t, int8_t c)
{
	return (t * c) >> 5;
}

static void
undo_predictor(const struct transform *t, uint32_t *p, int ysize)
{
	int w = t->xsize, tiles = SUBSAMPLE(w, t->bits);

	p[0] = add_pixels(p[0], 0xff000000u);
	for (int x = 1; x < w; x++)
		p[x] = add_pixels(p[x], p[x - 1]);
	for (int y = 1; y < ysize; y++) {
		uint32_t *row = p + (size_t)y * w;
		const uint32_t *modes = t->data + (size_t)(y >> t->bits) * tiles;

		row[0] = add_pixels(row[0], row[-w]);
		/* At the right edge, top[1] is the first pixel of the row */
		for (int x = 1; x < w; x++)
			row[x] = add_pixels(row[x], predict(modes[x >> t->bits] >>
			    8 & 0xf, row[x - 1], row + x - w));
	}
}

static void
undo_cross_color(const struct transform *t, uint32_t *p, int ysize)
{
	int w = t->xsize, tiles = SUBSAMPLE(w, t->bits);

	for (int y = 0; y < ysize; y++) {
		const uint32_t *m = t->data + (size_t)(y >> t->bits) * tiles;

		for (int x = 0; x < w; x++, p++) {
			uint32_t code = m[x >> t->bits], argb = *p;
			int8_t green = argb >> 8;
			int red = argb >> 16 & 0xff, blue = argb & 0xff;

			red = (red + color_delta(code, green)) & 0xff;
			blue += color_delta(code >> 8, green);
			blue = (blue + color_delta(code >> 16, red)) & 0xff;
			*p = (argb & 0xff00ff00u) | (uint32_t)red << 16 | blue;
		}
	}
}

static uint32_t *
undo_color_indexing(const struct transform *t, uint32_t *p, int ysize)
{
	int w = t->xsize, bpp = 8 >> t->bits, mask = (1 << t->bits) - 1;
	uint32_t *out = checkedmalloc((size_t)w * ysize * sizeof(*out));
	uint32_t *in = p, *o = out;

	for (int y = 0; y < ysize; y++) {
		uint32_t packed = 0;

		for (int x = 0; x < w; x++) {
			if ((x & mask) == 0)
				packed = *in++ >> 8 & 0xff;
			*o++ = t->data[packed & ((1 << bpp) - 1)];
			packed >>= bpp;
		}
	}
	free(p);
	return out;
}

/* Undoes the transforms in reverse order */
static uint32_t *
undo_transforms(struct vp8l *d, uint32_t *p, int ysize)
{
	while (d->ntransforms > 0) {
		struct transform *t = &d->transforms[--d->ntransforms];
		size_t n = (size_t)t->xsize * ysize;

		switch (t->type) {
		case PREDICTOR:
			undo_predictor(t, p, ysize);
			break;
		case CROSS_COLOR:
			undo_cross_color(t, p, ysize);
			break;
		case SUBTRACT_GREEN:
			for (size_t i = 0; i < n; i++) {
				uint32_t g = p[i] >> 8 & 0xff;

				p[i] = (p[i] & 0xff00ff00u) |
				    (((p[i] & 0x00ff00ffu) + (g << 16 | g)) &
				    0x00ff00ffu);
			}
			break;
		case COLOR_INDEXING:
			p = undo_color_indexing(t, p, ysize);
			break;
		}
		free(t->data);
	}
	return p;
}

/* The pixels of a lossless image, or of the alpha of a lossy one */
static uint32_t *
decode_vp8l(struct vp8l *d, int xsize, int ysize)
{
	uint32_t *argb = read_stream(d, &xsize, ysize, 1);

	return undo_transforms(d, argb, ysize);
}

static void
read_vp8l(const uint8_t *buf, size_t len, image *image)
{
	int channels = 3 + (image->alpha != NULL);
	uint8_t *row = checkedmalloc((size_t)image->x * channels);
	struct vp8l d;
	uint32_t *argb, *p;

	memset(&d, 0, sizeof(d));
	lbits_init(&d.br, buf, len);
	/* Signature, size, alpha and version are known already */
	bits_get(&d.br, 20);
	bits_get(&d.br, 20);
	p = argb = decode_vp8l(&d, image->x, image->y);

	for (int y = 0; y < image->y; y++) {
		uint8_t *o = row;

		for (int x = 0; x < image->x; x++, p++) {
			*o++ = *p >> 16;
			*o++ = *p >> 8;
			*o++ = *p;
			if (channels == 4)
				*o++ = *p >> 24;
		}
		image_set_row(image, y, row);
	}
	free(argb);
	free(row);
}

/*
 * The lossy format, VP8 key frames, see RFC 6386.  This is the decoder
 * of libwebp, whose results differ from the reference decoder in rare
 * cases.
 */

/* Intra prediction modes */
#define B_DC_PRED	0
#define B_TM_PRED	1
#define B_VE_PRED	2
#define B_HE_PRED	3
#define B_RD_PRED	4
#define B_VR_PRED	5
#define B_LD_PRED	6
#define B_VL_PRED	7
#define B_HD_PRED	8
#define B_HU_PRED	9
#define DC_PRED		B_DC_PRED	/* of 16x16 luma and chroma */
#define TM_PRED		B_TM_PRED
#define V_PRED		B_VE_PRED
#define H_PRED		B_HE_PRED
#define DC_PRED_NOTOP	4		/* at the edges of the image */
#define DC_PRED_NOLEFT	5
#define DC_PRED_NOTOPLEFT 6

/* A macroblock is predicted in a work area with its neighbors */
#define BPS		32
#define Y_OFF		(BPS * 1 + 8)
#define U_OFF		(Y_OFF + BPS * 16 + BPS)
#define V_OFF		(U_OFF + 16)
#define YUV_SIZE	(BPS * 17 + BPS * 9)

static const uint8_t vp8_dc_table[128] = {
	4, 5, 6, 7, 8, 9, 10, 10,
	11, 12, 13, 14, 15, 16, 17, 17,
	18, 19, 20, 20, 21, 21, 22, 22,
	23, 23, 24, 25, 25, 26, 27, 28,
	29, 30, 31, 32, 33, 34, 35, 36,
	37, 37, 38, 39, 40, 41, 42, 43,
	44, 45, 46, 46, 47, 48, 49, 50,
	51, 52, 53, 54, 55, 56, 57, 58,
	59, 60, 61, 62, 63, 64, 65, 66,
	67, 68, 69, 70, 71, 72, 73, 74,
	75, 76, 76, 77, 78, 79, 80, 81,
	82, 83, 84, 85, 86, 87, 88, 89,
	91, 93, 95, 96, 98, 100, 101, 102,
	104, 106, 108, 110, 112, 114, 116, 118,
	122, 124, 126, 128, 130, 132, 134, 136,
	138, 140, 143, 145, 148, 151, 154, 157
};

static const uint16_t vp8_ac_table[128] = {
	4, 5, 6, 7, 8, 9, 10, 11,
	12, 13, 14, 15, 16, 17, 18, 19,
	20, 21, 22, 23, 24, 25, 26, 27,
	28, 29, 30, 31, 32, 33, 34, 35,
	36, 37, 38, 39, 40, 41, 42, 43,
	44, 45, 46, 47, 48, 49, 50, 51,
	52, 53, 54, 55, 56, 57, 58, 60,
	62, 64, 66, 68, 70, 72, 74, 76,
	78, 80, 82, 84, 86, 88, 90, 92,
	94, 96, 98, 100, 102, 104, 106, 108,
	110, 112, 114, 116, 119, 122, 125, 128,
	131, 134, 137, 140, 143, 146, 149, 152,
	155, 158, 161, 164, 167, 170, 173, 177,
	181, 185, 189, 193, 197, 201, 205, 209,
	213, 217, 221, 225, 229, 234, 239, 245,
	249, 254, 259, 264, 269, 274, 279, 284
};

static const uint8_t vp8_coef_probs[4][8][3][11] = {
	{ { { 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 } },
	  { { 253, 136, 254, 255, 228, 219, 128, 128, 128, 128, 128 },
	    { 189, 129, 242, 255, 227, 213, 255, 219, 128, 128, 128 },
	    { 106, 126, 227, 252, 214, 209, 255, 255, 128, 128, 128 } },
	  { { 1, 98, 248, 255, 236, 226, 255, 255, 128, 128, 128 },
	    { 181, 133, 238, 254, 221, 234, 255, 154, 128, 128, 128 },
	    { 78, 134, 202, 247, 198, 180, 255, 219, 128, 128, 128 } },
	  { { 1, 185, 249, 255, 243, 255, 128, 128, 128, 128, 128 },
	    { 184, 150, 247, 255, 236, 224, 128, 128, 128, 128, 128 },
	    { 77, 110, 216, 255, 236, 230, 128, 128, 128, 128, 128 } },
	  { { 1, 101, 251, 255, 241, 255, 128, 128, 128, 128, 128 },
	    { 170, 139, 241, 252, 236, 209, 255, 255, 128, 128, 128 },
	    { 37, 116, 196, 243, 228, 255, 255, 255, 128, 128, 128 } },
	  { { 1, 204, 254, 255, 245, 255, 128, 128, 128, 128, 128 },
	    { 207, 160, 250, 255, 238, 128, 128, 128, 128, 128, 128 },
	    { 102, 103, 231, 255, 211, 171, 128, 128, 128, 128, 128 } },
	  { { 1, 152, 252, 255, 240, 255, 128, 128, 128, 128, 128 },
	    { 177, 135, 243, 255, 234, 225, 128, 128, 128, 128, 128 },
	    { 80, 129, 211, 255, 194, 224, 128, 128, 128, 128, 128 } },
	  { { 1, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 246, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 255, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 } } },
	{ { { 198, 35, 237, 223, 193, 187, 162, 160, 145, 155, 62 },
	    { 131, 45, 198, 221, 172, 176, 220, 157, 252, 221, 1 },
	    { 68, 47, 146, 208, 149, 167, 221, 162, 255, 223, 128 } },
	  { { 1, 149, 241, 255, 221, 224, 255, 255, 128, 128, 128 },
	    { 184, 141, 234, 253, 222, 220, 255, 199, 128, 128, 128 },
	    { 81, 99, 181, 242, 176, 190, 249, 202, 255, 255, 128 } },
	  { { 1, 129, 232, 253, 214, 197, 242, 196, 255, 255, 128 },
	    { 99, 121, 210, 250, 201, 198, 255, 202, 128, 128, 128 },
	    { 23, 91, 163, 242, 170, 187, 247, 210, 255, 255, 128 } },
	  { { 1, 200, 246, 255, 234, 255, 128, 128, 128, 128, 128 },
	    { 109, 178, 241, 255, 231, 245, 255, 255, 128, 128, 128 },
	    { 44, 130, 201, 253, 205, 192, 255, 255, 128, 128, 128 } },
	  { { 1, 132, 239, 251, 219, 209, 255, 165, 128, 128, 128 },
	    { 94, 136, 225, 251, 218, 190, 255, 255, 128, 128, 128 },
	    { 22, 100, 174, 245, 186, 161, 255, 199, 128, 128, 128 } },
	  { { 1, 182, 249, 255, 232, 235, 128, 128, 128, 128, 128 },
	    { 124, 143, 241, 255, 227, 234, 128, 128, 128, 128, 128 },
	    { 35, 77, 181, 251, 193, 211, 255, 205, 128, 128, 128 } },
	  { { 1, 157, 247, 255, 236, 231, 255, 255, 128, 128, 128 },
	    { 121, 141, 235, 255, 225, 227, 255, 255, 128, 128, 128 },
	    { 45, 99, 188, 251, 195, 217, 255, 224, 128, 128, 128 } },
	  { { 1, 1, 251, 255, 213, 255, 128, 128, 128, 128, 128 },
	    { 203, 1, 248, 255, 255, 128, 128, 128, 128, 128, 128 },
	    { 137, 1, 177, 255, 224, 255, 128, 128, 128, 128, 128 } } },
	{ { { 253, 9, 248, 251, 207, 208, 255, 192, 128, 128, 128 },
	    { 175, 13, 224, 243, 193, 185, 249, 198, 255, 255, 128 },
	    { 73, 17, 171, 221, 161, 179, 236, 167, 255, 234, 128 } },
	  { { 1, 95, 247, 253, 212, 183, 255, 255, 128, 128, 128 },
	    { 239, 90, 244, 250, 211, 209, 255, 255, 128, 128, 128 },
	    { 155, 77, 195, 248, 188, 195, 255, 255, 128, 128, 128 } },
	  { { 1, 24, 239, 251, 218, 219, 255, 205, 128, 128, 128 },
	    { 201, 51, 219, 255, 196, 186, 128, 128, 128, 128, 128 },
	    { 69, 46, 190, 239, 201, 218, 255, 228, 128, 128, 128 } },
	  { { 1, 191, 251, 255, 255, 128, 128, 128, 128, 128, 128 },
	    { 223, 165, 249, 255, 213, 255, 128, 128, 128, 128, 128 },
	    { 141, 124, 248, 255, 255, 128, 128, 128, 128, 128, 128 } },
	  { { 1, 16, 248, 255, 255, 128, 128, 128, 128, 128, 128 },
	    { 190, 36, 230, 255, 236, 255, 128, 128, 128, 128, 128 },
	    { 149, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128 } },
	  { { 1, 226, 255, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 247, 192, 255, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 240, 128, 255, 128, 128, 128, 128, 128, 128, 128, 128 } },
	  { { 1, 134, 252, 255, 255, 128, 128, 128, 128, 128, 128 },
	    { 213, 62, 250, 255, 255, 128, 128, 128, 128, 128, 128 },
	    { 55, 93, 255, 128, 128, 128, 128, 128, 128, 128, 128 } },
	  { { 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128 } } },
	{ { { 202, 24, 213, 235, 186, 191, 220, 160, 240, 175, 255 },
	    { 126, 38, 182, 232, 169, 184, 228, 174, 255, 187, 128 },
	    { 61, 46, 138, 219, 151, 178, 240, 170, 255, 216, 128 } },
	  { { 1, 112, 230, 250, 199, 191, 247, 159, 255, 255, 128 },
	    { 166, 109, 228, 252, 211, 215, 255, 174, 128, 128, 128 },
	    { 39, 77, 162, 232, 172, 180, 245, 178, 255, 255, 128 } },
	  { { 1, 52, 220, 246, 198, 199, 249, 220, 255, 255, 128 },
	    { 124, 74, 191, 243, 183, 193, 250, 221, 255, 255, 128 },
	    { 24, 71, 130, 219, 154, 170, 243, 182, 255, 255, 128 } },
	  { { 1, 182, 225, 249, 219, 240, 255, 224, 128, 128, 128 },
	    { 149, 150, 226, 252, 216, 205, 255, 171, 128, 128, 128 },
	    { 28, 108, 170, 242, 183, 194, 254, 223, 255, 255, 128 } },
	  { { 1, 81, 230, 252, 204, 203, 255, 192, 128, 128, 128 },
	    { 123, 102, 209, 247, 188, 196, 255, 233, 128, 128, 128 },
	    { 20, 95, 153, 243, 164, 173, 255, 203, 128, 128, 128 } },
	  { { 1, 222, 248, 255, 216, 213, 128, 128, 128, 128, 128 },
	    { 168, 175, 246, 252, 235, 205, 255, 255, 128, 128, 128 },
	    { 47, 116, 215, 255, 211, 212, 255, 255, 128, 128, 128 } },
	  { { 1, 121, 236, 253, 212, 214, 255, 255, 128, 128, 128 },
	    { 141, 84, 213, 252, 201, 202, 255, 219, 128, 128, 128 },
	    { 42, 80, 160, 240, 162, 185, 255, 205, 128, 128, 128 } },
	  { { 1, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 244, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128 },
	    { 238, 1, 255, 128, 128, 128, 128, 128, 128, 128, 128 } } }
};

static const uint8_t vp8_coef_update[4][8][3][11] = {
	{ { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 176, 246, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 223, 241, 252, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 249, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 244, 252, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 234, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 253, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 246, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 239, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 251, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 251, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 254, 253, 255, 254, 255, 255, 255, 255, 255, 255 },
	    { 250, 255, 254, 255, 254, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } } },
	{ { { 217, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 225, 252, 241, 253, 255, 255, 254, 255, 255, 255, 255 },
	    { 234, 250, 241, 250, 253, 255, 253, 254, 255, 255, 255 } },
	  { { 255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 223, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 238, 253, 254, 254, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 248, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 249, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 253, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 247, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 252, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 253, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 254, 253, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } } },
	{ { { 186, 251, 250, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 234, 251, 244, 254, 255, 255, 255, 255, 255, 255, 255 },
	    { 251, 251, 243, 253, 254, 255, 254, 255, 255, 255, 255 } },
	  { { 255, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 236, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 251, 253, 253, 254, 254, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 254, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } } },
	{ { { 248, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 250, 254, 252, 254, 255, 255, 255, 255, 255, 255, 255 },
	    { 248, 254, 249, 253, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 246, 253, 253, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 252, 254, 251, 254, 254, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 254, 252, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 248, 254, 253, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 253, 255, 254, 254, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 251, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 245, 251, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 253, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 251, 253, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 252, 253, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 252, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 249, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 254, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 253, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 250, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } },
	  { { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 },
	    { 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255 } } }
};

static const uint8_t vp8_bmode_probs[10][10][9] = {
	{ { 231, 120, 48, 89, 115, 113, 120, 152, 112 },
	  { 152, 179, 64, 126, 170, 118, 46, 70, 95 },
	  { 175, 69, 143, 80, 85, 82, 72, 155, 103 },
	  { 56, 58, 10, 171, 218, 189, 17, 13, 152 },
	  { 114, 26, 17, 163, 44, 195, 21, 10, 173 },
	  { 121, 24, 80, 195, 26, 62, 44, 64, 85 },
	  { 144, 71, 10, 38, 171, 213, 144, 34, 26 },
	  { 170, 46, 55, 19, 136, 160, 33, 206, 71 },
	  { 63, 20, 8, 114, 114, 208, 12, 9, 226 },
	  { 81, 40, 11, 96, 182, 84, 29, 16, 36 } },
	{ { 134, 183, 89, 137, 98, 101, 106, 165, 148 },
	  { 72, 187, 100, 130, 157, 111, 32, 75, 80 },
	  { 66, 102, 167, 99, 74, 62, 40, 234, 128 },
	  { 41, 53, 9, 178, 241, 141, 26, 8, 107 },
	  { 74, 43, 26, 146, 73, 166, 49, 23, 157 },
	  { 65, 38, 105, 160, 51, 52, 31, 115, 128 },
	  { 104, 79, 12, 27, 217, 255, 87, 17, 7 },
	  { 87, 68, 71, 44, 114, 51, 15, 186, 23 },
	  { 47, 41, 14, 110, 182, 183, 21, 17, 194 },
	  { 66, 45, 25, 102, 197, 189, 23, 18, 22 } },
	{ { 88, 88, 147, 150, 42, 46, 45, 196, 205 },
	  { 43, 97, 183, 117, 85, 38, 35, 179, 61 },
	  { 39, 53, 200, 87, 26, 21, 43, 232, 171 },
	  { 56, 34, 51, 104, 114, 102, 29, 93, 77 },
	  { 39, 28, 85, 171, 58, 165, 90, 98, 64 },
	  { 34, 22, 116, 206, 23, 34, 43, 166, 73 },
	  { 107, 54, 32, 26, 51, 1, 81, 43, 31 },
	  { 68, 25, 106, 22, 64, 171, 36, 225, 114 },
	  { 34, 19, 21, 102, 132, 188, 16, 76, 124 },
	  { 62, 18, 78, 95, 85, 57, 50, 48, 51 } },
	{ { 193, 101, 35, 159, 215, 111, 89, 46, 111 },
	  { 60, 148, 31, 172, 219, 228, 21, 18, 111 },
	  { 112, 113, 77, 85, 179, 255, 38, 120, 114 },
	  { 40, 42, 1, 196, 245, 209, 10, 25, 109 },
	  { 88, 43, 29, 140, 166, 213, 37, 43, 154 },
	  { 61, 63, 30, 155, 67, 45, 68, 1, 209 },
	  { 100, 80, 8, 43, 154, 1, 51, 26, 71 },
	  { 142, 78, 78, 16, 255, 128, 34, 197, 171 },
	  { 41, 40, 5, 102, 211, 183, 4, 1, 221 },
	  { 51, 50, 17, 168, 209, 192, 23, 25, 82 } },
	{ { 138, 31, 36, 171, 27, 166, 38, 44, 229 },
	  { 67, 87, 58, 169, 82, 115, 26, 59, 179 },
	  { 63, 59, 90, 180, 59, 166, 93, 73, 154 },
	  { 40, 40, 21, 116, 143, 209, 34, 39, 175 },
	  { 47, 15, 16, 183, 34, 223, 49, 45, 183 },
	  { 46, 17, 33, 183, 6, 98, 15, 32, 183 },
	  { 57, 46, 22, 24, 128, 1, 54, 17, 37 },
	  { 65, 32, 73, 115, 28, 128, 23, 128, 205 },
	  { 40, 3, 9, 115, 51, 192, 18, 6, 223 },
	  { 87, 37, 9, 115, 59, 77, 64, 21, 47 } },
	{ { 104, 55, 44, 218, 9, 54, 53, 130, 226 },
	  { 64, 90, 70, 205, 40, 41, 23, 26, 57 },
	  { 54, 57, 112, 184, 5, 41, 38, 166, 213 },
	  { 30, 34, 26, 133, 152, 116, 10, 32, 134 },
	  { 39, 19, 53, 221, 26, 114, 32, 73, 255 },
	  { 31, 9, 65, 234, 2, 15, 1, 118, 73 },
	  { 75, 32, 12, 51, 192, 255, 160, 43, 51 },
	  { 88, 31, 35, 67, 102, 85, 55, 186, 85 },
	  { 56, 21, 23, 111, 59, 205, 45, 37, 192 },
	  { 55, 38, 70, 124, 73, 102, 1, 34, 98 } },
	{ { 125, 98, 42, 88, 104, 85, 117, 175, 82 },
	  { 95, 84, 53, 89, 128, 100, 113, 101, 45 },
	  { 75, 79, 123, 47, 51, 128, 81, 171, 1 },
	  { 57, 17, 5, 71, 102, 57, 53, 41, 49 },
	  { 38, 33, 13, 121, 57, 73, 26, 1, 85 },
	  { 41, 10, 67, 138, 77, 110, 90, 47, 114 },
	  { 115, 21, 2, 10, 102, 255, 166, 23, 6 },
	  { 101, 29, 16, 10, 85, 128, 101, 196, 26 },
	  { 57, 18, 10, 102, 102, 213, 34, 20, 43 },
	  { 117, 20, 15, 36, 163, 128, 68, 1, 26 } },
	{ { 102, 61, 71, 37, 34, 53, 31, 243, 192 },
	  { 69, 60, 71, 38, 73, 119, 28, 222, 37 },
	  { 68, 45, 128, 34, 1, 47, 11, 245, 171 },
	  { 62, 17, 19, 70, 146, 85, 55, 62, 70 },
	  { 37, 43, 37, 154, 100, 163, 85, 160, 1 },
	  { 63, 9, 92, 136, 28, 64, 32, 201, 85 },
	  { 75, 15, 9, 9, 64, 255, 184, 119, 16 },
	  { 86, 6, 28, 5, 64, 255, 25, 248, 1 },
	  { 56, 8, 17, 132, 137, 255, 55, 116, 128 },
	  { 58, 15, 20, 82, 135, 57, 26, 121, 40 } },
	{ { 164, 50, 31, 137, 154, 133, 25, 35, 218 },
	  { 51, 103, 44, 131, 131, 123, 31, 6, 158 },
	  { 86, 40, 64, 135, 148, 224, 45, 183, 128 },
	  { 22, 26, 17, 131, 240, 154, 14, 1, 209 },
	  { 45, 16, 21, 91, 64, 222, 7, 1, 197 },
	  { 56, 21, 39, 155, 60, 138, 23, 102, 213 },
	  { 83, 12, 13, 54, 192, 255, 68, 47, 28 },
	  { 85, 26, 85, 85, 128, 128, 32, 146, 171 },
	  { 18, 11, 7, 63, 144, 171, 4, 4, 246 },
	  { 35, 27, 10, 146, 174, 171, 12, 26, 128 } },
	{ { 190, 80, 35, 99, 180, 80, 126, 54, 45 },
	  { 85, 126, 47, 87, 176, 51, 41, 20, 32 },
	  { 101, 75, 128, 139, 118, 146, 116, 128, 85 },
	  { 56, 41, 15, 176, 236, 85, 37, 9, 62 },
	  { 71, 30, 17, 119, 118, 255, 17, 18, 138 },
	  { 101, 38, 60, 138, 55, 70, 43, 26, 142 },
	  { 146, 36, 19, 30, 171, 255, 97, 27, 20 },
	  { 138, 45, 61, 62, 219, 1, 81, 188, 64 },
	  { 32, 41, 20, 117, 151, 142, 20, 21, 163 },
	  { 112, 19, 12, 61, 195, 128, 48, 4, 24 } }
};

static const uint8_t vp8_zigzag[16] = {
	0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};

/* Band of each coefficient, and one more */
static const uint8_t vp8_bands[17] = {
	0, 1, 2, 3, 6, 4, 5, 6, 6, 6, 6, 6, 6, 6, 6, 7, 0
};

static const uint8_t vp8_cat3[] = { 173, 148, 140, 0 };
static const uint8_t vp8_cat4[] = { 176, 155, 140, 135, 0 };
static const uint8_t vp8_cat5[] = { 180, 157, 141, 134, 130, 0 };
static const uint8_t vp8_cat6[] = {
	254, 254, 243, 230, 196, 177, 153, 140, 133, 130, 129, 0
};
static const uint8_t *const vp8_cats[4] = {
	vp8_cat3, vp8_cat4, vp8_cat5, vp8_cat6
};

/*
 * The boolean entropy decoder.  Like libwebp on 64 bit systems, it loads
 * 56 bits at a time while it can, reads past the end once and reads signs
 * in a simpler way, all of which matters only for damaged data.
 */
struct bdec {
	const uint8_t *buf, *end;
	uint64_t value;
	uint32_t range;		/* minus one */
	int bits;		/* bits of value below the current 8 */
	int eof;		/* the data ran out */
};

static void
bdec_load(struct bdec *br)
{
	if (br->end - br->buf >= 8) {
		uint64_t v = 0;

		for (int i = 0; i < 7; i++)
			v = v << 8 | *br->buf++;
		br->value = v | br->value << 56;
		br->bits += 56;
	} else if (br->buf < br->end) {
		br->bits += 8;
		br->value = *br->buf++ | br->value << 8;
	} else if (!br->eof) {
		br->value <<= 8;
		br->bits += 8;
		br->eof = 1;
	} else
		br->bits = 0;
}

static void
bdec_init(struct bdec *br, const uint8_t *buf, size_t len)
{
	br->buf = buf;
	br->end = buf + len;
	br->value = 0;
	br->range = 255 - 1;
	br->bits = -8;
	br->eof = 0;
	bdec_load(br);
}

static int
bdec_bit(struct bdec *br, int prob)
{
	uint32_t range = br->range, split, value;
	int bit;

	if (br->bits < 0)
		bdec_load(br);
	split = (range * prob) >> 8;
	value = (uint32_t)(br->value >> br->bits);
	bit = value > split;
	if (bit) {
		range -= split;
		br->value -= (uint64_t)(split + 1) << br->bits;
	} else
		range = split + 1;
	while (range < 0x80) {
		range <<= 1;
		br->bits--;
	}
	br->range = range - 1;
	return bit;
}

/* The same as bdec_bit(br, 0x80), unless the data is damaged */
static int
bdec_sign(struct bdec *br)
{
	uint32_t split, value;
	int sign;

	if (br->bits < 0)
		bdec_load(br);
	split = br->range >> 1;
	value = (uint32_t)(br->value >> br->bits);
	sign = (split - value) >> 31;
	if (sign) {
		br->range--;
		br->value -= (uint64_t)(split + 1) << br->bits;
	}
	br->range |= 1;
	br->bits--;
	return sign;
}

static uint32_t
bdec_value(struct bdec *br, int bits)
{
	uint32_t v = 0;

	while (bits-- > 0)
		v |= (uint32_t)bdec_bit(br, 0x80) << bits;
	return v;
}

static int
bdec_signed(struct bdec *br, int bits)
{
	int v = bdec_value(br, bits);

	return bdec_bit(br, 0x80) ? -v : v;
}

/* Non-zero coefficients of the edges, for the contexts */
struct vp8_nz {
	uint8_t nz, nz_dc;
};

/* A macroblock of the current row */
struct vp8_block {
	int16_t coeffs[384];
	uint32_t nz_y, nz_uv;	/* 2 bits per subblock for the transform */
	uint8_t imodes[16];
	uint8_t is_i4x4, uvmode, segment, skip;
};

/* Loop filtering of a macroblock */
struct vp8_filter {
	uint8_t limit, ilevel, inner, hev_thresh;
};

struct vp8_quant {
	int y1[2], y2[2], uv[2];
};

struct vp8 {
	struct bdec br, parts[8];
	int nparts;		/* minus one */
	int mb_w, mb_h;

	int use_segment, update_map, absolute_delta;
	int quantizer[4], filter_strength[4];
	uint8_t segment_probs[3];

	int filter_type;	/* none, simple or complex */
	int simple, level, sharpness, use_lf_delta;
	int ref_lf_delta[4], mode_lf_delta[4];
	struct vp8_filter fstrengths[4][2];

	struct vp8_quant dqm[4];
	uint8_t probs[4][8][3][11];
	int use_skip, skip_prob;

	uint8_t *intra_t, intra_l[4];	/* modes of the edges */
	struct vp8_nz *nz;		/* the left one, then the top ones */
	struct vp8_block *blocks;
	struct vp8_filter *finfo;	/* of all macroblocks */
	uint8_t *y, *u, *v;		/* the decoded frame */
	int y_stride, uv_stride;
};

static void
vp8_segment_header(struct vp8 *d)
{
	struct bdec *br = &d->br;

	d->absolute_delta = 1;
	memset(d->segment_probs, 255, sizeof(d->segment_probs));
	d->use_segment = bdec_bit(br, 0x80);
	if (d->use_segment) {
		d->update_map = bdec_bit(br, 0x80);
		if (bdec_bit(br, 0x80)) {
			d->absolute_delta = bdec_bit(br, 0x80);
			for (int s = 0; s < 4; s++)
				d->quantizer[s] = bdec_bit(br, 0x80) ?
				    bdec_signed(br, 7) : 0;
			for (int s = 0; s < 4; s++)
				d->filter_strength[s] = bdec_bit(br, 0x80) ?
				    bdec_signed(br, 6) : 0;
		}
		if (d->update_map)
			for (int s = 0; s < 3; s++)
				d->segment_probs[s] = bdec_bit(br, 0x80) ?
				    bdec_value(br, 8) : 255;
	}
	if (br->eof)
		DAMAGED();
}

static void
vp8_filter_header(struct vp8 *d)
{
	struct bdec *br = &d->br;

	d->simple = bdec_bit(br, 0x80);
	d->level = bdec_value(br, 6);
	d->sharpness = bdec_value(br, 3);
	d->use_lf_delta = bdec_bit(br, 0x80);
	if (d->use_lf_delta && bdec_bit(br, 0x80)) {
		for (int i = 0; i < 4; i++)
			if (bdec_bit(br, 0x80))
				d->ref_lf_delta[i] = bdec_signed(br, 6);
		for (int i = 0; i < 4; i++)
			if (bdec_bit(br, 0x80))
				d->mode_lf_delta[i] = bdec_signed(br, 6);
	}
	d->filter_type = d->level == 0 ? 0 : d->simple ? 1 : 2;
	if (br->eof)
		DAMAGED();
}

/* The partitions of the coefficients, the last one takes the rest */
static void
vp8_partitions(struct vp8 *d, const uint8_t *buf, size_t len)
{
	const uint8_t *sizes = buf, *start;
	size_t last;

	d->nparts = (1 << bdec_value(&d->br, 2)) - 1;
	last = d->nparts;
	if (len < 3 * last)
		TRUNCATED();
	start = buf + 3 * last;
	len -= 3 * last;
	for (size_t p = 0; p < last; p++, sizes += 3) {
		size_t size = get_le24(sizes);

		if (size > len)
			size = len;
		bdec_init(&d->parts[p], start, size);
		start += size;
		len -= size;
	}
	if (len == 0)
		TRUNCATED();
	bdec_init(&d->parts[last], start, len);
}

static inline int
clip(int v, int max)
{
	return v < 0 ? 0 : v > max ? max : v;
}

static void
vp8_quantizers(struct vp8 *d)
{
	struct bdec *br = &d->br;
	int base = bdec_value(br, 7), delta[5];

	for (int i = 0; i < 5; i++)
		delta[i] = bdec_bit(br, 0x80) ? bdec_signed(br, 4) : 0;

	for (int i = 0; i < 4; i++) {
		struct vp8_quant *m = &d->dqm[i];
		int q;

		if (d->use_segment) {
			q = d->quantizer[i];
			if (!d->absolute_delta)
				q += base;
		} else if (i > 0) {
			d->dqm[i] = d->dqm[0];
			continue;
		} else
			q = base;

		m->y1[0] = vp8_dc_table[clip(q + delta[0], 127)];
		m->y1[1] = vp8_ac_table[clip(q, 127)];
		m->y2[0] = vp8_dc_table[clip(q + delta[1], 127)] * 2;
		/* x * 155 / 100 */
		m->y2[1] = vp8_ac_table[clip(q + delta[2], 127)] * 101581 >> 16;
		if (m->y2[1] < 8)
			m->y2[1] = 8;
		m->uv[0] = vp8_dc_table[clip(q + delta[3], 117)];
		m->uv[1] = vp8_ac_table[clip(q + delta[4], 127)];
	}
}

static void
vp8_probabilities(struct vp8 *d)
{
	struct bdec *br = &d->br;

	for (int t = 0; t < 4; t++)
		for (int b = 0; b < 8; b++)
			for (int c = 0; c < 3; c++)
				for (int p = 0; p < 11; p++)
					d->probs[t][b][c][p] = bdec_bit(br,
					    vp8_coef_update[t][b][c][p]) ?
					    bdec_value(br, 8) :
					    vp8_coef_probs[t][b][c][p];
	d->use_skip = bdec_bit(br, 0x80);
	if (d->use_skip)
		d->skip_prob = bdec_value(br, 8);
}

static void
vp8_intra_mode(struct vp8 *d, int mb_x)
{
	struct bdec *br = &d->br;
	struct vp8_block *b = d->blocks + mb_x;
	uint8_t *top = d->intra_t + 4 * mb_x, *left = d->intra_l;

	if (d->update_map)
		b->segment = !bdec_bit(br, d->segment_probs[0]) ?
		    bdec_bit(br, d->segment_probs[1]) :
		    bdec_bit(br, d->segment_probs[2]) + 2;
	else
		b->segment = 0;
	if (d->use_skip)
		b->skip = bdec_bit(br, d->skip_prob);

	b->is_i4x4 = !bdec_bit(br, 145);
	if (!b->is_i4x4) {
		int ymode = bdec_bit(br, 156) ?
		    (bdec_bit(br, 128) ? TM_PRED : H_PRED) :
		    (bdec_bit(br, 163) ? V_PRED : DC_PRED);

		b->imodes[0] = ymode;
		memset(top, ymode, 4);
		memset(left, ymode, 4);
	} else {
		uint8_t *modes = b->imodes;

		for (int y = 0; y < 4; y++) {
			int ymode = left[y];

			for (int x = 0; x < 4; x++) {
				const uint8_t *p = vp8_bmode_probs[top[x]][ymode];

				if (!bdec_bit(br, p[0]))
					ymode = B_DC_PRED;
				else if (!bdec_bit(br, p[1]))
					ymode = B_TM_PRED;
				else if (!bdec_bit(br, p[2]))
					ymode = B_VE_PRED;
				else if (!bdec_bit(br, p[3]))
					ymode = !bdec_bit(br, p[4]) ? B_HE_PRED :
					    !bdec_bit(br, p[5]) ? B_RD_PRED :
					    B_VR_PRED;
				else
					ymode = !bdec_bit(br, p[6]) ? B_LD_PRED :
					    !bdec_bit(br, p[7]) ? B_VL_PRED :
					    !bdec_bit(br, p[8]) ? B_HD_PRED :
					    B_HU_PRED;
				top[x] = ymode;
			}
			memcpy(modes, top, 4);
			modes += 4;
			left[y] = ymode;
		}
	}
	b->uvmode = !bdec_bit(br, 142) ? DC_PRED : !bdec_bit(br, 114) ?
	    V_PRED : bdec_bit(br, 183) ? TM_PRED : H_PRED;
}

static int
vp8_large_value(struct bdec *br, const uint8_t *p)
{
	int v;

	if (!bdec_bit(br, p[3])) {
		if (!bdec_bit(br, p[4]))
			v = 2;
		else
			v = 3 + bdec_bit(br, p[5]);
	} else if (!bdec_bit(br, p[6])) {
		if (!bdec_bit(br, p[7]))
			v = 5 + bdec_bit(br, 159);
		else {
			v = 7 + 2 * bdec_bit(br, 165);
			v += bdec_bit(br, 145);
		}
	} else {
		int bit1 = bdec_bit(br, p[8]);
		int cat = 2 * bit1 + bdec_bit(br, p[9 + bit1]);

		v = 0;
		for (const uint8_t *tab = vp8_cats[cat]; *tab; tab++)
			v += v + bdec_bit(br, *tab);
		v += 3 + (8 << cat);
	}
	return v;
}

/* Returns the position of the last non-zero coefficient plus one */
static int
vp8_coeffs(struct bdec *br, uint8_t (*bands)[3][11], int ctx,
    const int *dq, int n, int16_t *out)
{
	const uint8_t *p = bands[vp8_bands[n]][ctx];

	for (; n < 16; n++) {
		int v;

		if (!bdec_bit(br, p[0]))
			return n;
		while (!bdec_bit(br, p[1])) {
			p = bands[vp8_bands[++n]][0];
			if (n == 16)
				return 16;
		}
		if (!bdec_bit(br, p[2])) {
			v = 1;
			p = bands[vp8_bands[n + 1]][1];
		} else {
			v = vp8_large_value(br, p);
			p = bands[vp8_bands[n + 1]][2];
		}
		/* Stored in 16 bits like libwebp, even if it overflows */
		out[vp8_zigzag[n]] = (bdec_sign(br) ? -v : v) * dq[n > 0];
	}
	return 16;
}

static inline uint32_t
nz_code(uint32_t nz_coeffs, int nz, int dc_nz)
{
	return nz_coeffs << 2 | (nz > 3 ? 3 : nz > 1 ? 2 : dc_nz);
}

static void
vp8_wht(const int16_t *in, int16_t *out)
{
	int tmp[16];

	for (int i = 0; i < 4; i++) {
		int a0 = in[0 + i] + in[12 + i];
		int a1 = in[4 + i] + in[8 + i];
		int a2 = in[4 + i] - in[8 + i];
		int a3 = in[0 + i] - in[12 + i];

		tmp[0 + i] = a0 + a1;
		tmp[8 + i] = a0 - a1;
		tmp[4 + i] = a3 + a2;
		tmp[12 + i] = a3 - a2;
	}
	for (int i = 0; i < 4; i++) {
		int dc = tmp[0 + i * 4] + 3;
		int a0 = dc + tmp[3 + i * 4];
		int a1 = tmp[1 + i * 4] + tmp[2 + i * 4];
		int a2 = tmp[1 + i * 4] - tmp[2 + i * 4];
		int a3 = dc - tmp[3 + i * 4];

		out[0] = (a0 + a1) >> 3;
		out[16] = (a3 + a2) >> 3;
		out[32] = (a0 - a1) >> 3;
		out[48] = (a3 - a2) >> 3;
		out += 64;
	}
}

/* Returns whether all coefficients are zero */
static int
vp8_residuals(struct vp8 *d, int mb_x, struct bdec *br)
{
	struct vp8_block *block = d->blocks + mb_x;
	struct vp8_nz *mb = d->nz + 1 + mb_x, *left = d->nz;
	const struct vp8_quant *q = &d->dqm[block->segment];
	uint8_t (*ac)[3][11];
	int16_t *dst = block->coeffs;
	uint32_t nz_y = 0, nz_uv = 0, out_t_nz, out_l_nz;
	uint8_t tnz, lnz;
	int first;

	memset(dst, 0, 384 * sizeof(*dst));
	if (!block->is_i4x4) {
		int16_t dc[16] = { 0 };
		int nz = vp8_coeffs(br, d->probs[1], mb->nz_dc + left->nz_dc,
		    q->y2, 0, dc);

		mb->nz_dc = left->nz_dc = nz > 0;
		if (nz > 1)
			vp8_wht(dc, dst);
		else {
			int dc0 = (dc[0] + 3) >> 3;

			for (int i = 0; i < 16 * 16; i += 16)
				dst[i] = dc0;
		}
		first = 1;
		ac = d->probs[0];
	} else {
		first = 0;
		ac = d->probs[3];
	}

	tnz = mb->nz & 0x0f;
	lnz = left->nz & 0x0f;
	for (int y = 0; y < 4; y++) {
		uint32_t nz_coeffs = 0;
		int l = lnz & 1;

		for (int x = 0; x < 4; x++) {
			int nz = vp8_coeffs(br, ac, l + (tnz & 1), q->y1, first,
			    dst);

			l = nz > first;
			tnz = (tnz >> 1) | (l << 7);
			nz_coeffs = nz_code(nz_coeffs, nz, dst[0] != 0);
			dst += 16;
		}
		tnz >>= 4;
		lnz = (lnz >> 1) | (l << 7);
		nz_y = (nz_y << 8) | nz_coeffs;
	}
	out_t_nz = tnz;
	out_l_nz = lnz >> 4;

	for (int ch = 0; ch < 4; ch += 2) {
		uint32_t nz_coeffs = 0;

		tnz = mb->nz >> (4 + ch);
		lnz = left->nz >> (4 + ch);
		for (int y = 0; y < 2; y++) {
			int l = lnz & 1;

			for (int x = 0; x < 2; x++) {
				int nz = vp8_coeffs(br, d->probs[2],
				    l + (tnz & 1), q->uv, 0, dst);

				l = nz > 0;
				tnz = (tnz >> 1) | (l << 3);
				nz_coeffs = nz_code(nz_coeffs, nz, dst[0] != 0);
				dst += 16;
			}
			tnz >>= 2;
			lnz = (lnz >> 1) | (l << 5);
		}
		nz_uv |= nz_coeffs << (4 * ch);
		out_t_nz |= (tnz << 4) << ch;
		out_l_nz |= (lnz & 0xf0) << ch;
	}
	mb->nz = out_t_nz;
	left->nz = out_l_nz;

	block->nz_y = nz_y;
	block->nz_uv = nz_uv;
	return !(nz_y | nz_uv);
}

static void
vp8_decode_mb(struct vp8 *d, int mb_x, int mb_y, struct bdec *br)
{
	struct vp8_block *block = d->blocks + mb_x;
	struct vp8_nz *mb = d->nz + 1 + mb_x, *left = d->nz;
	int skip = d->use_skip ? block->skip : 0;

	if (!skip)
		skip = vp8_residuals(d, mb_x, br);
	else {
		left->nz = mb->nz = 0;
		if (!block->is_i4x4)
			left->nz_dc = mb->nz_dc = 0;
		block->nz_y = block->nz_uv = 0;
	}

	if (d->filter_type > 0) {
		struct vp8_filter *f = d->finfo + (size_t)mb_y * d->mb_w + mb_x;

		*f = d->fstrengths[block->segment][block->is_i4x4];
		f->inner |= !skip;
	}
	if (br->eof)
		TRUNCATED();
}

/*
 * Intra prediction, in the work area with the samples above and to the
 * left of the block
 */

#define DST(x, y)	dst[(x) + (y) * BPS]
#define AVG3(a, b, c)	((uint8_t)(((a) + 2 * (b) + (c) + 2) >> 2))
#define AVG2(a, b)	(((a) + (b) + 1) >> 1)

static inline uint8_t
clip8(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void
true_motion(uint8_t *dst, int size)
{
	const uint8_t *top = dst - BPS;

	for (int y = 0; y < size; y++, dst += BPS)
		for (int x = 0; x < size; x++)
			dst[x] = clip8(top[x] + dst[-1] - top[-1]);
}

static void
put_block(int v, uint8_t *dst, int size)
{
	for (int j = 0; j < size; j++)
		memset(dst + j * BPS, v, size);
}

/* Prediction of 16x16 luma or 8x8 chroma */
static void
pred_block(int mode, uint8_t *dst, int size)
{
	int dc = 0, shift = size == 16 ? 4 : 3;

	switch (mode) {
	case DC_PRED:
		for (int j = 0; j < size; j++)
			dc += dst[-1 + j * BPS] + dst[j - BPS];
		put_block((dc + size) >> (shift + 1), dst, size);
		break;
	case TM_PRED:
		true_motion(dst, size);
		break;
	case V_PRED:
		for (int j = 0; j < size; j++)
			memcpy(dst + j * BPS, dst - BPS, size);
		break;
	case H_PRED:
		for (int j = 0; j < size; j++)
			memset(dst + j * BPS, dst[j * BPS - 1], size);
		break;
	case DC_PRED_NOTOP:
	case DC_PRED_NOLEFT:
		for (int j = 0; j < size; j++)
			dc += mode == DC_PRED_NOTOP ? dst[-1 + j * BPS] :
			    dst[j - BPS];
		put_block((dc + size / 2) >> shift, dst, size);
		break;
	default:
		put_block(0x80, dst, size);
		break;
	}
}

static void
pred4(int mode, uint8_t *dst)
{
	const uint8_t *top = dst - BPS;
	const int X = top[-1], A = top[0], B = top[1], C = top[2], D = top[3];
	const int E = top[4], F = top[5], G = top[6], H = top[7];
	const int I = dst[-1], J = dst[-1 + BPS], K = dst[-1 + 2 * BPS];
	const int L = dst[-1 + 3 * BPS];
	uint8_t v[4];
	int dc = 4;

	switch (mode) {
	case B_DC_PRED:
		for (int i = 0; i < 4; i++)
			dc += top[i] + dst[-1 + i * BPS];
		for (int i = 0; i < 4; i++)
			memset(dst + i * BPS, dc >> 3, 4);
		break;
	case B_TM_PRED:
		true_motion(dst, 4);
		break;
	case B_VE_PRED:
		v[0] = AVG3(X, A, B);
		v[1] = AVG3(A, B, C);
		v[2] = AVG3(B, C, D);
		v[3] = AVG3(C, D, E);
		for (int i = 0; i < 4; i++)
			memcpy(dst + i * BPS, v, 4);
		break;
	case B_HE_PRED:
		memset(dst + 0 * BPS, AVG3(X, I, J), 4);
		memset(dst + 1 * BPS, AVG3(I, J, K), 4);
		memset(dst + 2 * BPS, AVG3(J, K, L), 4);
		memset(dst + 3 * BPS, AVG3(K, L, L), 4);
		break;
	case B_RD_PRED:
		DST(0, 3) = AVG3(J, K, L);
		DST(1, 3) = DST(0, 2) = AVG3(I, J, K);
		DST(2, 3) = DST(1, 2) = DST(0, 1) = AVG3(X, I, J);
		DST(3, 3) = DST(2, 2) = DST(1, 1) = DST(0, 0) = AVG3(A, X, I);
		DST(3, 2) = DST(2, 1) = DST(1, 0) = AVG3(B, A, X);
		DST(3, 1) = DST(2, 0) = AVG3(C, B, A);
		DST(3, 0) = AVG3(D, C, B);
		break;
	case B_VR_PRED:
		DST(0, 0) = DST(1, 2) = AVG2(X, A);
		DST(1, 0) = DST(2, 2) = AVG2(A, B);
		DST(2, 0) = DST(3, 2) = AVG2(B, C);
		DST(3, 0) = AVG2(C, D);
		DST(0, 3) = AVG3(K, J, I);
		DST(0, 2) = AVG3(J, I, X);
		DST(0, 1) = DST(1, 3) = AVG3(I, X, A);
		DST(1, 1) = DST(2, 3) = AVG3(X, A, B);
		DST(2, 1) = DST(3, 3) = AVG3(A, B, C);
		DST(3, 1) = AVG3(B, C, D);
		break;
	case B_LD_PRED:
		DST(0, 0) = AVG3(A, B, C);
		DST(1, 0) = DST(0, 1) = AVG3(B, C, D);
		DST(2, 0) = DST(1, 1) = DST(0, 2) = AVG3(C, D, E);
		DST(3, 0) = DST(2, 1) = DST(1, 2) = DST(0, 3) = AVG3(D, E, F);
		DST(3, 1) = DST(2, 2) = DST(1, 3) = AVG3(E, F, G);
		DST(3, 2) = DST(2, 3) = AVG3(F, G, H);
		DST(3, 3) = AVG3(G, H, H);
		break;
	case B_VL_PRED:
		DST(0, 0) = AVG2(A, B);
		DST(1, 0) = DST(0, 2) = AVG2(B, C);
		DST(2, 0) = DST(1, 2) = AVG2(C, D);
		DST(3, 0) = DST(2, 2) = AVG2(D, E);
		DST(0, 1) = AVG3(A, B, C);
		DST(1, 1) = DST(0, 3) = AVG3(B, C, D);
		DST(2, 1) = DST(1, 3) = AVG3(C, D, E);
		DST(3, 1) = DST(2, 3) = AVG3(D, E, F);
		DST(3, 2) = AVG3(E, F, G);
		DST(3, 3) = AVG3(F, G, H);
		break;
	case B_HD_PRED:
		DST(0, 0) = DST(2, 1) = AVG2(I, X);
		DST(0, 1) = DST(2, 2) = AVG2(J, I);
		DST(0, 2) = DST(2, 3) = AVG2(K, J);
		DST(0, 3) = AVG2(L, K);
		DST(3, 0) = AVG3(A, B, C);
		DST(2, 0) = AVG3(X, A, B);
		DST(1, 0) = DST(3, 1) = AVG3(I, X, A);
		DST(1, 1) = DST(3, 2) = AVG3(J, I, X);
		DST(1, 2) = DST(3, 3) = AVG3(K, J, I);
		DST(1, 3) = AVG3(L, K, J);
		break;
	default:
		DST(0, 0) = AVG2(I, J);
		DST(2, 0) = DST(0, 1) = AVG2(J, K);
		DST(2, 1) = DST(0, 2) = AVG2(K, L);
		DST(1, 0) = AVG3(I, J, K);
		DST(3, 0) = DST(1, 1) = AVG3(J, K, L);
		DST(3, 1) = DST(1, 2) = AVG3(K, L, L);
		DST(3, 2) = DST(2, 2) = DST(0, 3) = DST(1, 3) = DST(2, 3) =
		    DST(3, 3) = L;
		break;
	}
}

#undef DST
#undef AVG3
#undef AVG2

/* The inverse transform, adding to the prediction */

#define MUL1(a)		((int)(((int64_t)(a) * 20091) >> 16) + (a))
#define MUL2(a)		((int)(((int64_t)(a) * 35468) >> 16))
#define STORE(x, y, v)	dst[(x) + (y) * BPS] = \
			    clip8(dst[(x) + (y) * BPS] + ((v) >> 3))

static void
idct(const int16_t *in, uint8_t *dst)
{
	int tmp[16], *t = tmp;

	for (int i = 0; i < 4; i++, in++, t += 4) {
		int a = in[0] + in[8];
		int b = in[0] - in[8];
		int c = MUL2(in[4]) - MUL1(in[12]);
		int d = MUL1(in[4]) + MUL2(in[12]);

		t[0] = a + d;
		t[1] = b + c;
		t[2] = b - c;
		t[3] = a - d;
	}
	t = tmp;
	for (int i = 0; i < 4; i++, t++, dst += BPS) {
		int dc = t[0] + 4;
		int a = dc + t[8];
		int b = dc - t[8];
		int c = MUL2(t[4]) - MUL1(t[12]);
		int d = MUL1(t[4]) + MUL2(t[12]);

		STORE(0, 0, a + d);
		STORE(1, 0, b + c);
		STORE(2, 0, b - c);
		STORE(3, 0, a - d);
	}
}

/* Only in[0], in[1] and in[4] are non-zero */
static void
idct_ac3(const int16_t *in, uint8_t *dst)
{
	int a = in[0] + 4;
	int c4 = MUL2(in[4]), d4 = MUL1(in[4]);
	int c1 = MUL2(in[1]), d1 = MUL1(in[1]);
	int rows[4] = { a + d4, a + c4, a - c4, a - d4 };

	for (int y = 0; y < 4; y++) {
		STORE(0, y, rows[y] + d1);
		STORE(1, y, rows[y] + c1);
		STORE(2, y, rows[y] - c1);
		STORE(3, y, rows[y] - d1);
	}
}

static void
idct_dc(const int16_t *in, uint8_t *dst)
{
	int dc = in[0] + 4;

	for (int y = 0; y < 4; y++)
		for (int x = 0; x < 4; x++)
			STORE(x, y, dc);
}

#undef MUL1
#undef MUL2
#undef STORE

/* As the code of the subblock in nz_y says */
static void
transform(uint32_t bits, const int16_t *src, uint8_t *dst)
{
	switch (bits >> 30) {
	case 3:
		idct(src, dst);
		break;
	case 2:
		idct_ac3(src, dst);
		break;
	case 1:
		idct_dc(src, dst);
		break;
	}
}

static void
transform_uv(uint32_t bits, const int16_t *src, uint8_t *dst)
{
	static const int offsets[4] = { 0, 4, 4 * BPS, 4 * BPS + 4 };

	if (!(bits & 0xff))
		return;
	for (int i = 0; i < 4; i++)
		if (bits & 0xaa)
			idct(src + 16 * i, dst + offsets[i]);
		else if (src[16 * i] != 0)
			idct_dc(src + 16 * i, dst + offsets[i]);
}

static int
check_mode(int mb_x, int mb_y, int mode)
{
	if (mode != B_DC_PRED)
		return mode;
	if (mb_x == 0)
		return mb_y == 0 ? DC_PRED_NOTOPLEFT : DC_PRED_NOLEFT;
	return mb_y == 0 ? DC_PRED_NOTOP : DC_PRED;
}

/*
 * Predicts and reconstructs a row of macroblocks.  The frame is not
 * filtered yet, so the neighbors are the unfiltered samples that the
 * prediction needs.
 */
static void
vp8_reconstruct(struct vp8 *d, int mb_y)
{
	static const uint16_t scan[16] = {
		0 + 0 * BPS, 4 + 0 * BPS, 8 + 0 * BPS, 12 + 0 * BPS,
		0 + 4 * BPS, 4 + 4 * BPS, 8 + 4 * BPS, 12 + 4 * BPS,
		0 + 8 * BPS, 4 + 8 * BPS, 8 + 8 * BPS, 12 + 8 * BPS,
		0 + 12 * BPS, 4 + 12 * BPS, 8 + 12 * BPS, 12 + 12 * BPS
	};
	uint8_t work[YUV_SIZE];
	uint8_t *y_dst = work + Y_OFF, *u_dst = work + U_OFF;
	uint8_t *v_dst = work + V_OFF;
	int ys = d->y_stride, uvs = d->uv_stride;

	for (int mb_x = 0; mb_x < d->mb_w; mb_x++) {
		const struct vp8_block *block = d->blocks + mb_x;
		uint8_t *fy = d->y + (size_t)mb_y * 16 * ys + mb_x * 16;
		uint8_t *fu = d->u + (size_t)mb_y * 8 * uvs + mb_x * 8;
		uint8_t *fv = d->v + (size_t)mb_y * 8 * uvs + mb_x * 8;
		uint32_t bits = block->nz_y;

		/* Above, 127 for the top row, with the corner */
		if (mb_y > 0) {
			memcpy(y_dst - BPS, fy - ys, 16);
			memcpy(u_dst - BPS, fu - uvs, 8);
			memcpy(v_dst - BPS, fv - uvs, 8);
			if (mb_x > 0) {
				y_dst[-1 - BPS] = fy[-1 - ys];
				u_dst[-1 - BPS] = fu[-1 - uvs];
				v_dst[-1 - BPS] = fv[-1 - uvs];
			} else
				y_dst[-1 - BPS] = u_dst[-1 - BPS] =
				    v_dst[-1 - BPS] = 129;
		} else {
			memset(y_dst - BPS - 1, 127, 16 + 4 + 1);
			memset(u_dst - BPS - 1, 127, 8 + 1);
			memset(v_dst - BPS - 1, 127, 8 + 1);
		}
		/* to the left, 129 for the first column */
		for (int j = 0; j < 16; j++)
			y_dst[j * BPS - 1] = mb_x > 0 ? fy[j * ys - 1] : 129;
		for (int j = 0; j < 8; j++) {
			u_dst[j * BPS - 1] = mb_x > 0 ? fu[j * uvs - 1] : 129;
			v_dst[j * BPS - 1] = mb_x > 0 ? fv[j * uvs - 1] : 129;
		}

		if (block->is_i4x4) {
			uint8_t *top_right = y_dst - BPS + 16;

			if (mb_y > 0) {
				if (mb_x >= d->mb_w - 1)
					memset(top_right, fy[-ys + 15], 4);
				else
					memcpy(top_right, fy - ys + 16, 4);
			}
			/* The subblocks on the right see the same */
			for (int j = 1; j < 4; j++)
				memcpy(top_right + 4 * j * BPS, top_right, 4);
			for (int n = 0; n < 16; n++, bits <<= 2) {
				uint8_t *dst = y_dst + scan[n];

				pred4(block->imodes[n], dst);
				transform(bits, block->coeffs + n * 16, dst);
			}
		} else {
			pred_block(check_mode(mb_x, mb_y, block->imodes[0]), y_dst, 16);
			if (bits != 0)
				for (int n = 0; n < 16; n++, bits <<= 2)
					transform(bits, block->coeffs + n * 16,
					    y_dst + scan[n]);
		}
		pred_block(check_mode(mb_x, mb_y, block->uvmode), u_dst, 8);
		pred_block(check_mode(mb_x, mb_y, block->uvmode), v_dst, 8);
		transform_uv(block->nz_uv, block->coeffs + 16 * 16, u_dst);
		transform_uv(block->nz_uv >> 8, block->coeffs + 20 * 16, v_dst);

		for (int j = 0; j < 16; j++)
			memcpy(fy + j * ys, y_dst + j * BPS, 16);
		for (int j = 0; j < 8; j++) {
			memcpy(fu + j * uvs, u_dst + j * BPS, 8);
			memcpy(fv + j * uvs, v_dst + j * BPS, 8);
		}
	}
}

/* The loop filter, RFC 6386 section 15 */

static inline int
sclip1(int v)
{
	return v < -128 ? -128 : v > 127 ? 127 : v;
}

static inline int
sclip2(int v)
{
	return v < -16 ? -16 : v > 15 ? 15 : v;
}

/* 4 pixels in, 2 pixels out */
static inline void
filter2(uint8_t *p, int step)
{
	int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
	int a = 3 * (q0 - p0) + sclip1(p1 - q1);
	int a1 = sclip2((a + 4) >> 3);
	int a2 = sclip2((a + 3) >> 3);

	p[-step] = clip8(p0 + a2);
	p[0] = clip8(q0 - a1);
}

/* 4 pixels in, 4 pixels out */
static inline void
filter4(uint8_t *p, int step)
{
	int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
	int a = 3 * (q0 - p0);
	int a1 = sclip2((a + 4) >> 3);
	int a2 = sclip2((a + 3) >> 3);
	int a3 = (a1 + 1) >> 1;

	p[-2 * step] = clip8(p1 + a3);
	p[-step] = clip8(p0 + a2);
	p[0] = clip8(q0 - a1);
	p[step] = clip8(q1 - a3);
}

/* 6 pixels in, 6 pixels out */
static inline void
filter6(uint8_t *p, int step)
{
	int p2 = p[-3 * step], p1 = p[-2 * step], p0 = p[-step];
	int q0 = p[0], q1 = p[step], q2 = p[2 * step];
	int a = sclip1(3 * (q0 - p0) + sclip1(p1 - q1));
	int a1 = (27 * a + 63) >> 7;
	int a2 = (18 * a + 63) >> 7;
	int a3 = (9 * a + 63) >> 7;

	p[-3 * step] = clip8(p2 + a3);
	p[-2 * step] = clip8(p1 + a2);
	p[-step] = clip8(p0 + a1);
	p[0] = clip8(q0 - a1);
	p[step] = clip8(q1 - a2);
	p[2 * step] = clip8(q2 - a3);
}

static inline int
hev(const uint8_t *p, int step, int thresh)
{
	int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];

	return abs(p1 - p0) > thresh || abs(q1 - q0) > thresh;
}

static inline int
needs_filter(const uint8_t *p, int step, int t)
{
	int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];

	return 4 * abs(p0 - q0) + abs(p1 - q1) <= t;
}

static inline int
needs_filter2(const uint8_t *p, int step, int t, int it)
{
	int p3 = p[-4 * step], p2 = p[-3 * step], p1 = p[-2 * step];
	int p0 = p[-step], q0 = p[0], q1 = p[step], q2 = p[2 * step];
	int q3 = p[3 * step];

	if (4 * abs(p0 - q0) + abs(p1 - q1) > t)
		return 0;
	return abs(p3 - p2) <= it && abs(p2 - p1) <= it &&
	    abs(p1 - p0) <= it && abs(q3 - q2) <= it &&
	    abs(q2 - q1) <= it && abs(q1 - q0) <= it;
}

/* Across an edge of size pixels, hstride steps across it */
static void
simple_filter(uint8_t *p, int hstride, int vstride, int thresh)
{
	int thresh2 = 2 * thresh + 1;

	for (int i = 0; i < 16; i++, p += vstride)
		if (needs_filter(p, hstride, thresh2))
			filter2(p, hstride);
}

static void
complex_filter(uint8_t *p, int hstride, int vstride, int size,
    const struct vp8_filter *f, int thresh, int inner)
{
	int thresh2 = 2 * thresh + 1;

	for (; size > 0; size--, p += vstride) {
		if (!needs_filter2(p, hstride, thresh2, f->ilevel))
			continue;
		if (hev(p, hstride, f->hev_thresh))
			filter2(p, hstride);
		else if (inner)
			filter4(p, hstride);
		else
			filter6(p, hstride);
	}
}

static void
vp8_filter_mb(struct vp8 *d, int mb_x, int mb_y)
{
	const struct vp8_filter *f = d->finfo + (size_t)mb_y * d->mb_w + mb_x;
	int ys = d->y_stride, uvs = d->uv_stride, limit = f->limit;
	uint8_t *y = d->y + (size_t)mb_y * 16 * ys + mb_x * 16;
	uint8_t *u = d->u + (size_t)mb_y * 8 * uvs + mb_x * 8;
	uint8_t *v = d->v + (size_t)mb_y * 8 * uvs + mb_x * 8;

	if (limit == 0)
		return;
	if (d->filter_type == 1) {
		if (mb_x > 0)
			simple_filter(y, 1, ys, limit + 4);
		if (f->inner)
			for (int i = 4; i < 16; i += 4)
				simple_filter(y + i, 1, ys, limit);
		if (mb_y > 0)
			simple_filter(y, ys, 1, limit + 4);
		if (f->inner)
			for (int i = 4; i < 16; i += 4)
				simple_filter(y + i * ys, ys, 1, limit);
		return;
	}

	if (mb_x > 0) {
		complex_filter(y, 1, ys, 16, f, limit + 4, 0);
		complex_filter(u, 1, uvs, 8, f, limit + 4, 0);
		complex_filter(v, 1, uvs, 8, f, limit + 4, 0);
	}
	if (f->inner) {
		for (int i = 4; i < 16; i += 4)
			complex_filter(y + i, 1, ys, 16, f, limit, 1);
		complex_filter(u + 4, 1, uvs, 8, f, limit, 1);
		complex_filter(v + 4, 1, uvs, 8, f, limit, 1);
	}
	if (mb_y > 0) {
		complex_filter(y, ys, 1, 16, f, limit + 4, 0);
		complex_filter(u, uvs, 1, 8, f, limit + 4, 0);
		complex_filter(v, uvs, 1, 8, f, limit + 4, 0);
	}
	if (f->inner) {
		for (int i = 4; i < 16; i += 4)
			complex_filter(y + i * ys, ys, 1, 16, f, limit, 1);
		complex_filter(u + 4 * uvs, uvs, 1, 8, f, limit, 1);
		complex_filter(v + 4 * uvs, uvs, 1, 8, f, limit, 1);
	}
}

/* The filtering of each segment, for macroblocks with or without i4x4 */
static void
vp8_filter_strengths(struct vp8 *d)
{
	for (int s = 0; s < 4; s++) {
		int base = d->level;

		if (d->use_segment) {
			base = d->filter_strength[s];
			if (!d->absolute_delta)
				base += d->level;
		}
		for (int i4x4 = 0; i4x4 <= 1; i4x4++) {
			struct vp8_filter *f = &d->fstrengths[s][i4x4];
			int level = base;

			if (d->use_lf_delta) {
				level += d->ref_lf_delta[0];
				if (i4x4)
					level += d->mode_lf_delta[0];
			}
			level = clip(level, 63);
			f->limit = 0;
			if (level > 0) {
				int ilevel = level;

				if (d->sharpness > 0) {
					ilevel >>= d->sharpness > 4 ? 2 : 1;
					if (ilevel > 9 - d->sharpness)
						ilevel = 9 - d->sharpness;
				}
				if (ilevel < 1)
					ilevel = 1;
				f->ilevel = ilevel;
				f->limit = 2 * level + ilevel;
				f->hev_thresh = level >= 40 ? 2 :
				    level >= 15 ? 1 : 0;
			}
			f->inner = i4x4;
		}
	}
}

/* Decodes the frame into the Y, U and V planes */
static void
vp8_decode_frame(struct vp8 *d, const uint8_t *buf, size_t len, int width,
    int height)
{
	uint32_t bits = get_le24(buf);
	size_t part0 = bits >> 5;

	/* The frame tag, the start code and the size are checked already */
	buf += 10;
	len -= 10;
	if (part0 > len)
		TRUNCATED();
	bdec_init(&d->br, buf, part0);
	buf += part0;
	len -= part0;

	/* Color space and clamping type are ignored */
	bdec_bit(&d->br, 0x80);
	bdec_bit(&d->br, 0x80);
	vp8_segment_header(d);
	vp8_filter_header(d);
	vp8_partitions(d, buf, len);
	vp8_quantizers(d);
	/* Probabilities are not saved for the next frame anyway */
	bdec_bit(&d->br, 0x80);
	vp8_probabilities(d);

	d->mb_w = (width + 15) >> 4;
	d->mb_h = (height + 15) >> 4;
	d->y_stride = 16 * d->mb_w;
	d->uv_stride = 8 * d->mb_w;
	d->y = checkedmalloc((size_t)d->y_stride * 16 * d->mb_h);
	d->u = checkedmalloc((size_t)d->uv_stride * 8 * d->mb_h);
	d->v = checkedmalloc((size_t)d->uv_stride * 8 * d->mb_h);
	d->intra_t = checkedcalloc(4 * d->mb_w, 1);
	d->nz = checkedcalloc(d->mb_w + 1, sizeof(*d->nz));
	d->blocks = checkedcalloc(d->mb_w, sizeof(*d->blocks));
	if (d->filter_type > 0) {
		d->finfo = checkedcalloc((size_t)d->mb_w * d->mb_h,
		    sizeof(*d->finfo));
		vp8_filter_strengths(d);
	}

	for (int mb_y = 0; mb_y < d->mb_h; mb_y++) {
		struct bdec *tokens = &d->parts[mb_y & d->nparts];

		for (int mb_x = 0; mb_x < d->mb_w; mb_x++)
			vp8_intra_mode(d, mb_x);
		if (d->br.eof)
			TRUNCATED();
		for (int mb_x = 0; mb_x < d->mb_w; mb_x++)
			vp8_decode_mb(d, mb_x, mb_y, tokens);
		d->nz[0].nz = d->nz[0].nz_dc = 0;
		memset(d->intra_l, B_DC_PRED, sizeof(d->intra_l));
		vp8_reconstruct(d, mb_y);
	}

	/* In order, as libwebp does it row by row */
	if (d->filter_type > 0)
		for (int mb_y = 0; mb_y < d->mb_h; mb_y++)
			for (int mb_x = 0; mb_x < d->mb_w; mb_x++)
				vp8_filter_mb(d, mb_x, mb_y);
}

/*
 * The alpha of a lossy image comes from an ALPH chunk, raw or as the
 * green of a lossless image, and filtered.
 */
static uint8_t *
decode_alpha(const uint8_t *buf, size_t len, int width, int height)
{
	size_t size = (size_t)width * height;
	uint8_t *alpha, *row;
	int method, filter;

	if (len <= 1)
		DAMAGED();
	method = buf[0] & 3;
	filter = buf[0] >> 2 & 3;
	/* Preprocessing matters only for dithering, which is off */
	if (method > 1 || (buf[0] >> 4 & 3) > 1 || buf[0] >> 6 != 0)
		DAMAGED();

	if (method == 0) {
		if (len - 1 < size)
			DAMAGED();
		alpha = checkedmalloc(size);
		memcpy(alpha, buf + 1, size);
	} else {
		struct vp8l d;
		uint32_t *argb;

		memset(&d, 0, sizeof(d));
		d.alpha = 1;
		lbits_init(&d.br, buf + 1, len - 1);
		argb = decode_vp8l(&d, width, height);
		alpha = checkedmalloc(size);
		for (size_t i = 0; i < size; i++)
			alpha[i] = argb[i] >> 8;
		free(argb);
	}

	/* Horizontal, vertical or gradient prediction */
	row = alpha;
	for (int y = 0; filter != 0 && y < height; y++, row += width) {
		const uint8_t *prev = row - width;

		if (y == 0 || filter == 1) {
			uint8_t pred = y == 0 ? 0 : prev[0];

			for (int x = 0; x < width; x++)
				pred = row[x] += pred;
		} else if (filter == 2) {
			for (int x = 0; x < width; x++)
				row[x] += prev[x];
		} else {
			uint8_t left = prev[0];

			for (int x = 0; x < width; x++) {
				left = row[x] += clip8(left + prev[x] -
				    (x > 0 ? prev[x - 1] : prev[0]));
			}
		}
	}
	return alpha;
}

/*
 * YUV to RGB conversion of libwebp, with its fancy upsampling: chroma
 * is interpolated between the samples, 9-3-3-1 at the nearest ones.
 */

static inline int
yuv_clip(int v)
{
	return (v & ~16383) == 0 ? v >> 6 : v < 0 ? 0 : 255;
}

static inline void
yuv_to_rgb(int y, int u, int v, uint8_t *rgb)
{
	int luma = (y * 19077) >> 8;

	rgb[0] = yuv_clip(luma + ((v * 26149) >> 8) - 14234);
	rgb[1] = yuv_clip(luma - ((u * 6419) >> 8) - ((v * 13320) >> 8) +
	    8708);
	rgb[2] = yuv_clip(luma + ((u * 33050) >> 8) - 17685);
}

/* Two rows of pixels between two rows of chroma, the bottom one maybe */
static void
upsample(const uint8_t *top_y, const uint8_t *bottom_y,
    const uint8_t *top_u, const uint8_t *top_v, const uint8_t *cur_u,
    const uint8_t *cur_v, uint8_t *top, uint8_t *bottom, int len, int step)
{
	int tl_u = top_u[0], tl_v = top_v[0], l_u = cur_u[0], l_v = cur_v[0];

	yuv_to_rgb(top_y[0], (3 * tl_u + l_u + 2) >> 2,
	    (3 * tl_v + l_v + 2) >> 2, top);
	if (bottom_y != NULL)
		yuv_to_rgb(bottom_y[0], (3 * l_u + tl_u + 2) >> 2,
		    (3 * l_v + tl_v + 2) >> 2, bottom);

	for (int x = 1; x <= (len - 1) >> 1; x++) {
		int t_u = top_u[x], t_v = top_v[x], u = cur_u[x], v = cur_v[x];
		int avg_u = tl_u + t_u + l_u + u + 8;
		int avg_v = tl_v + t_v + l_v + v + 8;
		int d12_u = (avg_u + 2 * (t_u + l_u)) >> 3;
		int d12_v = (avg_v + 2 * (t_v + l_v)) >> 3;
		int d03_u = (avg_u + 2 * (tl_u + u)) >> 3;
		int d03_v = (avg_v + 2 * (tl_v + v)) >> 3;

		yuv_to_rgb(top_y[2 * x - 1], (d12_u + tl_u) >> 1,
		    (d12_v + tl_v) >> 1, top + (2 * x - 1) * step);
		yuv_to_rgb(top_y[2 * x], (d03_u + t_u) >> 1,
		    (d03_v + t_v) >> 1, top + 2 * x * step);
		if (bottom_y != NULL) {
			yuv_to_rgb(bottom_y[2 * x - 1], (d03_u + l_u) >> 1,
			    (d03_v + l_v) >> 1, bottom + (2 * x - 1) * step);
			yuv_to_rgb(bottom_y[2 * x], (d12_u + u) >> 1,
			    (d12_v + v) >> 1, bottom + 2 * x * step);
		}
		tl_u = t_u;
		tl_v = t_v;
		l_u = u;
		l_v = v;
	}

	if (!(len & 1)) {
		yuv_to_rgb(top_y[len - 1], (3 * tl_u + l_u + 2) >> 2,
		    (3 * tl_v + l_v + 2) >> 2, top + (len - 1) * step);
		if (bottom_y != NULL)
			yuv_to_rgb(bottom_y[len - 1], (3 * l_u + tl_u + 2) >> 2,
			    (3 * l_v + tl_v + 2) >> 2, bottom + (len - 1) * step);
	}
}

static void
put_rgb_row(image *image, int y, uint8_t *row, const uint8_t *alpha)
{
	if (image->alpha != NULL)
		for (int x = 0; x < image->x; x++)
			row[4 * x + 3] = alpha != NULL ?
			    alpha[(size_t)y * image->x + x] : 255;
	image_set_row(image, y, row);
}

static void
read_vp8(const uint8_t *buf, size_t len, const uint8_t *alph,
    size_t alph_len, image *image)
{
	int w = image->x, h = image->y, step = 3 + (image->alpha != NULL);
	uint8_t *alpha = NULL, *rows;
	struct vp8 d;

	memset(&d, 0, sizeof(d));
	vp8_decode_frame(&d, buf, len, w, h);
	if (alph != NULL && image->alpha != NULL)
		alpha = decode_alpha(alph, alph_len, w, h);

	/* The first row, pairs of rows, and the last one if the height is even */
	rows = checkedmalloc(2 * (size_t)w * step);
	upsample(d.y, NULL, d.u, d.v, d.u, d.v, rows, NULL, w, step);
	put_rgb_row(image, 0, rows, alpha);
	for (int y = 1; y + 1 < h; y += 2) {
		const uint8_t *top_u = d.u + (size_t)(y >> 1) * d.uv_stride;
		const uint8_t *top_v = d.v + (size_t)(y >> 1) * d.uv_stride;
		const uint8_t *py = d.y + (size_t)y * d.y_stride;

		upsample(py, py + d.y_stride, top_u, top_v, top_u + d.uv_stride,
		    top_v + d.uv_stride, rows, rows + (size_t)w * step, w, step);
		put_rgb_row(image, y, rows, alpha);
		put_rgb_row(image, y + 1, rows + (size_t)w * step, alpha);
	}
	if (h > 1 && !(h & 1)) {
		const uint8_t *u = d.u + (size_t)((h - 1) >> 1) * d.uv_stride;
		const uint8_t *v = d.v + (size_t)((h - 1) >> 1) * d.uv_stride;

		upsample(d.y + (size_t)(h - 1) * d.y_stride, NULL, u, v, u, v,
		    rows, NULL, w, step);
		put_rgb_row(image, h - 1, rows, alpha);
	}

	free(rows);
	free(alpha);
	free(d.y);
	free(d.u);
	free(d.v);
	free(d.intra_t);
	free(d.nz);
	free(d.blocks);
	free(d.finfo);
}

/*
 * The container: RIFF with a simple VP8 or VP8L chunk, or an extended
 * one with a VP8X chunk first.  This checks what libwebp checks.
 */
static image *
read_webp(const uint8_t *buf, size_t len)
{
	const uint8_t *data = buf + 12, *alph = NULL;
	size_t size = len - 12, riff = get_le32(buf + 4), chunk, alph_len = 0;
	uint32_t width, height, cw = 0, ch = 0, bits;
	int vp8x = 0, has_alpha = 0, lossless, animation = 0;
	image *image;

	if (riff < 12 || riff > CHUNK_MAX)
		DAMAGED();
	if (riff > len - 8)
		TRUNCATED();
	if (size < 8)
		TRUNCATED();

	if (!memcmp(data, "VP8X", 4)) {
		size_t total = 4 + 8 + 10;

		if (get_le32(data + 4) != 10)
			DAMAGED();
		if (size < 18)
			TRUNCATED();
		bits = get_le32(data + 8);
		cw = 1 + get_le24(data + 12);
		ch = 1 + get_le24(data + 15);
		if ((uint64_t)cw * ch >= (uint64_t)1 << 32)
			DAMAGED();
		if (bits & FLAG_ANIMATION)
			die("animated WebP images are not supported");
		has_alpha = (bits & FLAG_ALPHA) != 0;
		vp8x = 1;
		data += 18;
		size -= 18;

		/* Skip chunks up to the image, but keep the alpha */
		for (;;) {
			size_t disk;

			if (size < 8) {
				if (animation)
					die("animated WebP images are not "
					    "supported");
				TRUNCATED();
			}
			chunk = get_le32(data + 4);
			if (chunk > CHUNK_MAX)
				DAMAGED();
			disk = (8 + chunk + 1) & ~(size_t)1;
			total += disk;
			if (total > riff)
				DAMAGED();
			if (!memcmp(data, "VP8 ", 4) || !memcmp(data, "VP8L", 4))
				break;
			if (size < disk)
				TRUNCATED();
			if (!memcmp(data, "ALPH", 4)) {
				alph = data + 8;
				alph_len = chunk;
			} else if (!memcmp(data, "ANMF", 4))
				animation = 1;
			data += disk;
			size -= disk;
		}
	}

	lossless = !memcmp(data, "VP8L", 4);
	if (!lossless && memcmp(data, "VP8 ", 4))
		DAMAGED();
	chunk = get_le32(data + 4);
	if (chunk > riff - 12)
		DAMAGED();
	if (chunk > size - 8)
		TRUNCATED();
	/* libwebp decodes up to the end of the file */
	data += 8;
	size -= 8;

	if (lossless) {
		if (size < 5)
			TRUNCATED();
		if (data[0] != 0x2f || data[4] >> 5 != 0)
			DAMAGED();
		bits = get_le32(data + 1);
		width = (bits & 0x3fff) + 1;
		height = (bits >> 14 & 0x3fff) + 1;
		has_alpha = bits >> 28 & 1;
	} else {
		if (size < 10)
			TRUNCATED();
		bits = get_le24(data);
		/* A shown key frame of a known profile */
		if (data[3] != 0x9d || data[4] != 0x01 || data[5] != 0x2a ||
		    (bits & 1) || (bits >> 1 & 7) > 3 || !(bits >> 4 & 1) ||
		    bits >> 5 >= chunk)
			DAMAGED();
		width = get_le16(data + 6) & 0x3fff;
		height = get_le16(data + 8) & 0x3fff;
		if (width == 0 || height == 0)
			DAMAGED();
	}
	if (vp8x && (width != cw || height != ch))
		DAMAGED();
	if (alph != NULL)
		has_alpha = 1;

	image = image_new(width, height, 3, has_alpha);
	if (lossless)
		read_vp8l(data, size, image);
	else
		read_vp8(data, size, alph, alph_len, image);
	return image;
}

/*
 * The writer, always lossless: a palette for few colors, or else the
 * subtract green and predictor transforms.  Then LZ77 with hash chains,
 * a color cache and prefix codes for the whole image.
 */

#define HASH_BITS	18
#define CHAIN_DEPTH	48
#define MAX_COPY	4096
#define MAX_DISTANCE	((1 << 20) - 120)
#define NO_POS		UINT32_MAX

/* Logarithms for the costs, without libm */
#define LOG_TABLE	4096
static float log2_table[LOG_TABLE];

static void
init_log2(void)
{
	for (int i = 1; i < LOG_TABLE; i++) {
		double m = i, r = 0, f = 1;

		while (m >= 2) {
			m /= 2;
			r++;
		}
		for (int k = 0; k < 24; k++) {
			m *= m;
			f /= 2;
			if (m >= 2) {
				m /= 2;
				r += f;
			}
		}
		log2_table[i] = r;
	}
}

static float
fast_log2(uint32_t v)
{
	int e = 0;

	while (v >= LOG_TABLE) {
		v >>= 1;
		e++;
	}
	return log2_table[v] + e;
}

static inline float
slog2(uint32_t v)
{
	return v < 2 ? 0 : v * fast_log2(v);
}

/* Bits for the symbols of a histogram, by their entropy */
static float
entropy(const uint32_t *counts, int n)
{
	uint32_t sum = 0;
	float bits = 0;

	for (int i = 0; i < n; i++) {
		sum += counts[i];
		bits -= slog2(counts[i]);
	}
	return bits + slog2(sum);
}

/* A code ready for writing, a single symbol takes no bits */
struct ecode {
	uint8_t len[MAX_ALPHABET];	/* as written in the header */
	uint8_t bits[MAX_ALPHABET];	/* as written in the data */
	uint16_t code[MAX_ALPHABET];
};

static void
make_code(const uint32_t *counts, int n, int limit, struct ecode *c)
{
	int used = 0;

	prefix_lengths(counts, n, limit, c->len);
	prefix_codes(c->len, n, c->code);
	for (int i = 0; i < n; i++)
		used += c->len[i] > 0;
	for (int i = 0; i < n; i++)
		c->bits[i] = used > 1 ? c->len[i] : 0;
}

static inline void
put_symbol(struct bitwriter *w, const struct ecode *c, int sym)
{
	bits_put(w, c->code[sym], c->bits[sym]);
}

static void
write_code(struct bitwriter *w, const struct ecode *c, int n)
{
	static const int extra_bits[3] = { 2, 3, 7 };
	uint16_t tok[MAX_ALPHABET];
	uint32_t hist[19] = { 0 };
	int sym[2] = { 0, 0 }, used = 0, nt, trimmed, ncl = 19;
	struct ecode *cl;

	for (int i = 0; i < n; i++)
		if (c->len[i] > 0) {
			if (used < 2)
				sym[used] = i;
			used++;
		}
	if (used <= 2 && sym[used == 2] < 256) {
		/* One or two symbols, an unused code gets one */
		bits_put(w, 1, 1);
		bits_put(w, used == 2, 1);
		if (sym[0] < 2) {
			bits_put(w, 0, 1);
			bits_put(w, sym[0], 1);
		} else {
			bits_put(w, 1, 1);
			bits_put(w, sym[0], 8);
		}
		if (used == 2)
			bits_put(w, sym[1], 8);
		return;
	}

	nt = length_symbols(c->len, n, tok);
	/* Zeros at the end need not be written */
	for (trimmed = nt; trimmed > 0 && ((tok[trimmed - 1] & 31) == 0 ||
	    (tok[trimmed - 1] & 31) >= 17); trimmed--)
		;
	if (trimmed < 2)
		trimmed = nt;
	for (int i = 0; i < trimmed; i++)
		hist[tok[i] & 31]++;
	cl = checkedmalloc(sizeof(*cl));
	make_code(hist, 19, 7, cl);
	while (ncl > 4 && cl->len[code_length_order[ncl - 1]] == 0)
		ncl--;

	bits_put(w, 0, 1);
	bits_put(w, ncl - 4, 4);
	for (int i = 0; i < ncl; i++)
		bits_put(w, cl->len[code_length_order[i]], 3);
	if (trimmed < nt) {
		int k = 0;

		while ((uint32_t)(trimmed - 2) >> (2 + 2 * k) != 0)
			k++;
		bits_put(w, 1, 1);
		bits_put(w, k, 3);
		bits_put(w, trimmed - 2, 2 + 2 * k);
	} else
		bits_put(w, 0, 1);
	for (int i = 0; i < trimmed; i++) {
		int t = tok[i] & 31;

		put_symbol(w, cl, t);
		if (t >= 16)
			bits_put(w, tok[i] >> 5, extra_bits[t - 16]);
	}
	free(cl);
}

/* Lengths and distances as a prefix and extra bits */
static void
prefix_encode(int v, int *sym, int *nbits, int *bits)
{
	int d = v - 1, hb = 0;

	if (v <= 4) {
		*sym = v - 1;
		*nbits = *bits = 0;
		return;
	}
	while (d >> (hb + 1))
		hb++;
	*nbits = hb - 1;
	*bits = d & ((1 << *nbits) - 1);
	*sym = 2 * hb + (d >> (hb - 1) & 1);
}

static int
distance_code(int xsize, int dist)
{
	static uint8_t lut[128];
	int y = dist / xsize, x = dist - y * xsize, c = 0;

	if (lut[0x18] == 0)
		for (int i = 0; i < 120; i++)
			lut[code_to_plane[i]] = i + 1;
	if (x <= 8 && y < 8)
		c = lut[y * 16 + 8 - x];
	else if (x > xsize - 8 && y < 7)
		c = lut[(y + 1) * 16 + 8 + xsize - x];
	return c != 0 ? c : dist + 120;
}

/* A literal pixel, or a copy of len pixels with a distance code */
struct ref {
	uint32_t argb_or_len;
	uint32_t dist;		/* 0 for a literal */
};

static inline uint32_t
pair_hash(const uint32_t *p)
{
	return (p[0] * 0x9e3779b1u ^ p[1] * 0x85ebca6bu) >> (32 - HASH_BITS);
}

static size_t
match_length(const uint32_t *a, const uint32_t *b, size_t max)
{
	size_t len = 0;

	while (len < max && a[len] == b[len])
		len++;
	return len;
}

struct lz77 {
	const uint32_t *argb;
	size_t n;
	int xsize;
	uint32_t *head, *chain;
};

/* The longest match, the closest one if several are as long */
static size_t
find_match(const struct lz77 *z, size_t i, size_t *dist)
{
	const uint32_t *argb = z->argb;
	size_t max = z->n - i < MAX_COPY ? z->n - i : MAX_COPY, best = 0;
	size_t near[2] = { 1, z->xsize };
	int depth = CHAIN_DEPTH;

	if (max < 2)
		return 0;
	for (int k = 0; k < 2; k++)
		if (near[k] <= i) {
			size_t len = match_length(argb + i - near[k], argb + i,
			    max);

			if (len > best) {
				best = len;
				*dist = near[k];
			}
		}
	for (uint32_t j = z->head[pair_hash(argb + i)];
	    j != NO_POS && best < max && depth-- > 0; j = z->chain[j]) {
		size_t len;

		if (i - j > MAX_DISTANCE)
			break;
		if (argb[j + best] != argb[i + best])
			continue;
		len = match_length(argb + j, argb + i, max);
		if (len > best) {
			best = len;
			*dist = i - j;
		}
	}
	return best;
}

static inline void
insert_hash(struct lz77 *z, size_t i)
{
	if (i + 1 < z->n) {
		uint32_t h = pair_hash(z->argb + i);

		z->chain[i] = z->head[h];
		z->head[h] = i;
	}
}

/* Worth a copy rather than literals */
static int
good_match(int xsize, size_t len, size_t dist)
{
	return len >= 3 || (len == 2 && distance_code(xsize, dist) <= 120);
}

static struct ref *
backward_refs(const uint32_t *argb, int xsize, int ysize, size_t *nrefs)
{
	struct lz77 z;
	size_t n = (size_t)xsize * ysize, k = 0, len, dist = 0;
	struct ref *refs = checkedmalloc(n * sizeof(*refs));

	z.argb = argb;
	z.n = n;
	z.xsize = xsize;
	z.head = checkedmalloc(((size_t)1 << HASH_BITS) * sizeof(*z.head));
	z.chain = checkedmalloc(n * sizeof(*z.chain));
	memset(z.head, 0xff, ((size_t)1 << HASH_BITS) * sizeof(*z.head));

	for (size_t i = 0; i < n;) {
		len = find_match(&z, i, &dist);
		if (len >= 2 && len < 64) {
			/* A longer match one pixel later wins */
			size_t dist2, len2;

			insert_hash(&z, i);
			len2 = find_match(&z, i + 1, &dist2);
			if (len2 > len + 1 && good_match(xsize, len2, dist2)) {
				refs[k].argb_or_len = argb[i];
				refs[k++].dist = 0;
				i++;
				len = len2;
				dist = dist2;
			} else
				z.head[pair_hash(argb + i)] = z.chain[i];
		}
		if (good_match(xsize, len, dist)) {
			refs[k].argb_or_len = len;
			refs[k++].dist = distance_code(xsize, dist);
		} else {
			refs[k].argb_or_len = argb[i];
			refs[k++].dist = 0;
			len = 1;
		}
		while (len-- > 0)
			insert_hash(&z, i++);
	}
	free(z.head);
	free(z.chain);
	*nrefs = k;
	return refs;
}

struct histo {
	uint32_t counts[5][MAX_ALPHABET];
};

static const int alphabet_sizes[5] = {
	NUM_LITERALS + NUM_LENGTHS, NUM_LITERALS, NUM_LITERALS, NUM_LITERALS,
	NUM_DISTANCES
};

/* Counts the symbols, or writes them */
static void
code_pixels(const struct ref *refs, size_t nrefs, const uint32_t *argb,
    int cache_bits, struct histo *h, struct bitwriter *w, struct ecode *c)
{
	uint32_t *cache = NULL;
	size_t pos = 0;

	if (cache_bits > 0)
		cache = checkedcalloc((size_t)1 << cache_bits, sizeof(*cache));
	for (size_t r = 0; r < nrefs; r++) {
		uint32_t a = refs[r].argb_or_len;
		int sym[4], n = 0, nbits, bits;

		if (refs[r].dist == 0) {
			uint32_t key = cache ? COLOR_HASH(a, cache_bits) : 0;

			if (cache != NULL && cache[key] == a) {
				sym[GREEN] = NUM_LITERALS + NUM_LENGTHS + key;
				n = 1;
			} else {
				sym[GREEN] = a >> 8 & 0xff;
				sym[RED] = a >> 16 & 0xff;
				sym[BLUE] = a & 0xff;
				sym[ALPHA] = a >> 24;
				n = 4;
			}
			if (cache != NULL)
				cache[key] = a;
			for (int i = 0; i < n; i++)
				if (h != NULL)
					h->counts[i][sym[i]]++;
				else
					put_symbol(w, &c[i], sym[i]);
			pos++;
			continue;
		}

		prefix_encode(a, &sym[0], &nbits, &bits);
		if (h != NULL)
			h->counts[GREEN][NUM_LITERALS + sym[0]]++;
		else {
			put_symbol(w, &c[GREEN], NUM_LITERALS + sym[0]);
			bits_put(w, bits, nbits);
		}
		prefix_encode(refs[r].dist, &sym[0], &nbits, &bits);
		if (h != NULL)
			h->counts[DIST][sym[0]]++;
		else {
			put_symbol(w, &c[DIST], sym[0]);
			bits_put(w, bits, nbits);
		}
		for (; cache != NULL && a > 0; a--, pos++)
			cache[COLOR_HASH(argb[pos], cache_bits)] = argb[pos];
		pos += a;
	}
	free(cache);
}

/* The color cache size that gives the fewest bits */
static int
best_cache_bits(const struct ref *refs, size_t nrefs, const uint32_t *argb,
    struct histo *h)
{
	float best = 0;
	int best_bits = 0;

	for (int bits = 0; bits <= 10; bits++) {
		float cost = 0;

		memset(h, 0, sizeof(*h));
		code_pixels(refs, nrefs, argb, bits, h, NULL, NULL);
		for (int i = 0; i < 4; i++) {
			int n = alphabet_sizes[i] + (i == GREEN && bits ?
			    1 << bits : 0);

			cost += entropy(h->counts[i], n);
			/* Roughly the cost of the code itself */
			for (int s = 0; s < n; s++)
				cost += h->counts[i][s] ? 4 : 0;
		}
		if (bits == 0 || cost < best) {
			best = cost;
			best_bits = bits;
		}
	}
	return best_bits;
}

/*
 * An image stream: the color cache, prefix codes and the pixels.  Only
 * the main image says that it has no meta prefix codes.
 */
static void
write_stream(struct bitwriter *w, const uint32_t *argb, int xsize, int ysize,
    int level0)
{
	struct histo *h = checkedmalloc(sizeof(*h));
	struct ecode *c = checkedmalloc(5 * sizeof(*c));
	size_t nrefs;
	struct ref *refs = backward_refs(argb, xsize, ysize, &nrefs);
	int cache_bits = best_cache_bits(refs, nrefs, argb, h);

	if (cache_bits > 0) {
		bits_put(w, 1, 1);
		bits_put(w, cache_bits, 4);
	} else
		bits_put(w, 0, 1);
	if (level0)
		bits_put(w, 0, 1);

	memset(h, 0, sizeof(*h));
	code_pixels(refs, nrefs, argb, cache_bits, h, NULL, NULL);
	for (int i = 0; i < 5; i++) {
		int n = alphabet_sizes[i] + (i == GREEN && cache_bits ?
		    1 << cache_bits : 0);

		make_code(h->counts[i], n, MAX_LENGTH, &c[i]);
		write_code(w, &c[i], n);
	}
	code_pixels(refs, nrefs, argb, cache_bits, NULL, w, c);

	free(refs);
	free(c);
	free(h);
}

static inline uint32_t
sub_pixels(uint32_t a, uint32_t b)
{
	return (((a | 0x00ff00ffu) - (b & 0xff00ff00u)) & 0xff00ff00u) |
	    (((a | 0xff00ff00u) - (b & 0x00ff00ffu)) & 0x00ff00ffu);
}

/* The residual of a pixel, with the special first row and column */
static inline uint32_t
residual(const uint32_t *argb, int xsize, int x, int y, int mode)
{
	const uint32_t *p = argb + (size_t)y * xsize + x;

	if (y == 0)
		return sub_pixels(*p, x == 0 ? 0xff000000u : p[-1]);
	if (x == 0)
		return sub_pixels(*p, p[-xsize]);
	return sub_pixels(*p, predict(mode, p[-1], p - xsize));
}

/* Bits of a tile's residuals given those so far, as libwebp counts */
static float
residual_cost(const uint32_t tile[4][256], const uint32_t acc[4][256])
{
	float cost = 0;

	for (int c = 0; c < 4; c++) {
		uint32_t sum = 0, sum_both = 0;
		float exp = 0.94f, near = tile[c][0];

		for (int i = 0; i < 256; i++) {
			sum += tile[c][i];
			sum_both += tile[c][i] + acc[c][i];
			cost -= slog2(tile[c][i]) + slog2(tile[c][i] + acc[c][i]);
		}
		cost += slog2(sum) + slog2(sum_both);
		/* Small residuals are better */
		for (int i = 1; i < 16; i++, exp *= 0.6f)
			near += exp * (tile[c][i] + tile[c][256 - i]);
		cost -= 0.1f * near;
	}
	return cost;
}

/*
 * Chooses the predictor of each tile by the entropy of its residuals,
 * returns the residuals and the predictors.
 */
static uint32_t *
predict_image(const uint32_t *argb, int xsize, int ysize, int bits,
    uint32_t **modes)
{
	int tw = SUBSAMPLE(xsize, bits), th = SUBSAMPLE(ysize, bits);
	uint32_t *res = checkedmalloc((size_t)xsize * ysize * sizeof(*res));
	uint32_t (*acc)[256] = checkedcalloc(4, sizeof(*acc));
	uint32_t (*tile)[256] = checkedmalloc(4 * sizeof(*tile));

	*modes = checkedmalloc((size_t)tw * th * sizeof(**modes));
	for (int ty = 0; ty < th; ty++)
		for (int tx = 0; tx < tw; tx++) {
			int x0 = tx << bits, y0 = ty << bits, best = 0;
			int x1 = x0 + (1 << bits), y1 = y0 + (1 << bits);
			int left = tx > 0 ?
			    (int)((*modes)[ty * tw + tx - 1] >> 8 & 0xf) : -1;
			int top = ty > 0 ?
			    (int)((*modes)[(ty - 1) * tw + tx] >> 8 & 0xf) : -1;
			float best_cost = 0;

			if (x1 > xsize)
				x1 = xsize;
			if (y1 > ysize)
				y1 = ysize;
			for (int mode = 0; mode < 14; mode++) {
				float cost;

				memset(tile, 0, 4 * sizeof(*tile));
				for (int y = y0; y < y1; y++)
					for (int x = x0; x < x1; x++) {
						uint32_t r = residual(argb, xsize,
						    x, y, mode);

						tile[0][r >> 24]++;
						tile[1][r >> 16 & 0xff]++;
						tile[2][r >> 8 & 0xff]++;
						tile[3][r & 0xff]++;
					}
				cost = residual_cost((const uint32_t (*)[256])tile,
				    (const uint32_t (*)[256])acc);
				/* Like modes compress better */
				if (mode == left)
					cost -= 15;
				if (mode == top)
					cost -= 15;
				if (mode == 0 || cost < best_cost) {
					best_cost = cost;
					best = mode;
				}
			}
			for (int y = y0; y < y1; y++)
				for (int x = x0; x < x1; x++) {
					uint32_t r = residual(argb, xsize, x, y,
					    best);

					res[(size_t)y * xsize + x] = r;
					acc[0][r >> 24]++;
					acc[1][r >> 16 & 0xff]++;
					acc[2][r >> 8 & 0xff]++;
					acc[3][r & 0xff]++;
				}
			(*modes)[ty * tw + tx] = 0xff000000u | best << 8;
		}
	free(acc);
	free(tile);
	return res;
}

/* Up to 256 colors, sorted, returns how many or 0 */
static int
find_palette(const uint32_t *argb, size_t n, uint32_t *palette)
{
	uint32_t table[1024];
	uint8_t used[1024] = { 0 };
	int count = 0;

	for (size_t i = 0; i < n; i++) {
		uint32_t key = (argb[i] * 0x1e35a7bdu) >> 22;

		while (used[key] && table[key] != argb[i])
			key = (key + 1) & 1023;
		if (used[key])
			continue;
		if (count == 256)
			return 0;
		used[key] = 1;
		table[key] = argb[i];
		palette[count++] = argb[i];
	}
	/* Insertion sort, it is short */
	for (int i = 1; i < count; i++) {
		uint32_t v = palette[i];
		int j = i;

		for (; j > 0 && palette[j - 1] > v; j--)
			palette[j] = palette[j - 1];
		palette[j] = v;
	}
	return count;
}

/* Indices in the green channel, packed if there are few colors */
static uint32_t *
index_image(const uint32_t *argb, int xsize, int ysize,
    const uint32_t *palette, int count, int bits)
{
	int w = SUBSAMPLE(xsize, bits), bpp = 8 >> bits;
	uint32_t *out = checkedcalloc((size_t)w * ysize, sizeof(*out));

	for (int y = 0; y < ysize; y++)
		for (int x = 0; x < xsize; x++) {
			uint32_t v = argb[(size_t)y * xsize + x];
			int lo = 0, hi = count - 1;

			while (lo < hi) {
				int mid = (lo + hi) / 2;

				if (palette[mid] < v)
					lo = mid + 1;
				else
					hi = mid;
			}
			out[(size_t)y * w + (x >> bits)] |=
			    (uint32_t)lo << (8 + bpp * (x & ((1 << bits) - 1)));
		}
	for (size_t i = 0; i < (size_t)w * ysize; i++)
		out[i] |= 0xff000000u;
	return out;
}

/* Tiles of 8 to 32 pixels, for at most about 2600 of them */
static int
tile_bits(int xsize, int ysize)
{
	int bits = 3;

	while (bits < 5 &&
	    (size_t)SUBSAMPLE(xsize, bits) * SUBSAMPLE(ysize, bits) > 2600)
		bits++;
	return bits;
}

static void
write_vp8l(struct bitwriter *w, uint32_t *argb, int xsize, int ysize)
{
	size_t n = (size_t)xsize * ysize;
	uint32_t palette[256], *data, *modes;
	int count = find_palette(argb, n, palette), bits;

	if (count > 0) {
		uint32_t delta[256];

		bits = count > 16 ? 0 : count > 4 ? 1 : count > 2 ? 2 : 3;
		bits_put(w, 1, 1);
		bits_put(w, COLOR_INDEXING, 2);
		bits_put(w, count - 1, 8);
		delta[0] = palette[0];
		for (int i = 1; i < count; i++)
			delta[i] = sub_pixels(palette[i], palette[i - 1]);
		write_stream(w, delta, count, 1, 0);
		data = index_image(argb, xsize, ysize, palette, count, bits);
		bits_put(w, 0, 1);
		write_stream(w, data, SUBSAMPLE(xsize, bits), ysize, 1);
		free(data);
		return;
	}

	for (size_t i = 0; i < n; i++) {
		uint32_t g = argb[i] >> 8 & 0xff;

		argb[i] = (argb[i] & 0xff00ff00u) |
		    (((argb[i] | 0xff00ff00u) - (g << 16 | g)) & 0x00ff00ffu);
	}
	bits_put(w, 1, 1);
	bits_put(w, SUBTRACT_GREEN, 2);

	bits = tile_bits(xsize, ysize);
	data = predict_image(argb, xsize, ysize, bits, &modes);
	bits_put(w, 1, 1);
	bits_put(w, PREDICTOR, 2);
	bits_put(w, bits - 2, 3);
	write_stream(w, modes, SUBSAMPLE(xsize, bits), SUBSAMPLE(ysize, bits),
	    0);
	free(modes);

	bits_put(w, 0, 1);
	write_stream(w, data, xsize, ysize, 1);
	free(data);
}

static void
write_webp(FILE *fout, image *image)
{
	int channels = 3 + (image->alpha != NULL);
	size_t n = (size_t)image->x * image->y, size, pad;
	uint8_t *row = checkedmalloc((size_t)image->x * channels), hdr[20];
	uint32_t *argb = checkedmalloc(n * sizeof(*argb)), *p = argb;
	struct bitwriter w;

	if (log2_table[2] == 0)
		init_log2();
	for (int y = 0; y < image->y; y++) {
		const uint8_t *s = row;

		image_get_row(image, y, row);
		for (int x = 0; x < image->x; x++, s += channels)
			*p++ = (uint32_t)(channels == 4 ? s[3] : 255) << 24 |
			    s[0] << 16 | s[1] << 8 | s[2];
	}
	free(row);

	memset(&w, 0, sizeof(w));
	bits_put(&w, 0x2f, 8);
	bits_put(&w, image->x - 1, 14);
	bits_put(&w, image->y - 1, 14);
	bits_put(&w, image->alpha != NULL, 1);
	bits_put(&w, 0, 3);
	write_vp8l(&w, argb, image->x, image->y);
	bits_align(&w);
	free(argb);

	/* RIFF chunks have an even size */
	size = w.len;
	pad = size & 1;
	memcpy(hdr, "RIFF", 4);
	put_le32(hdr + 4, 4 + 8 + size + pad);
	memcpy(hdr + 8, "WEBPVP8L", 8);
	put_le32(hdr + 16, size);
	fwrite(hdr, 1, sizeof(hdr), fout);
	fwrite(w.buf, 1, size, fout);
	if (pad)
		putc(0, fout);
	free(w.buf);
}

static int
detect_webp(const uint8_t *buf, size_t len)
{
	return len >= 12 && !memcmp(buf, "RIFF", 4) &&
	    !memcmp(buf + 8, "WEBP", 4);
}

const handler webp_handler = {
	"WebP", { "webp", NULL },
	CAP_ALPHA, WEBP_MAX_SIZE,
	detect_webp, read_webp, write_webp,
	lsb_init, lsb_get_bitmap, lsb_put_bitmap, lsb_preserve,
};
