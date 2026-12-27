/*
 * Deflate compressed data in zlib streams, RFC 1950 and 1951, as PNG and
 * TIFF use it.
 */

#ifndef DEFLATE_H
#define DEFLATE_H

#include <stddef.h>
#include <stdint.h>

uint32_t crc32_update(uint32_t, const uint8_t *, size_t);
uint32_t adler32_update(uint32_t, const uint8_t *, size_t);

/*
 * Decompresses a zlib stream into out, which holds *size bytes.  *size is
 * set to the number of bytes written, which is less if the stream ends
 * early.  Data that does not fit is ignored.  Returns -1 if the stream
 * is damaged or truncated before out is full, else 0.
 */
int zlib_inflate(const uint8_t *, size_t, uint8_t *out, size_t *size);

/* Bits are read least significant first, as deflate and WebP have them */
struct bitreader {
	const uint8_t *in;
	size_t len, pos;	/* pos may pass len, zeros are read there */
	uint64_t bits, limit;	/* limit is how many bits can be used */
	int nbits;
};

static inline void
bits_init(struct bitreader *r, const uint8_t *in, size_t len, uint64_t limit)
{
	*r = (struct bitreader){ in, len, 0, 0, limit, 0 };
}

/* At least 57 bits are loaded, the lowest 32 are returned */
static inline uint32_t
bits_peek(struct bitreader *r)
{
	for (; r->nbits <= 56; r->nbits += 8, r->pos++)
		if (r->pos < r->len)
			r->bits |= (uint64_t)r->in[r->pos] << r->nbits;
	return (uint32_t)r->bits;
}

static inline void
bits_skip(struct bitreader *r, int n)
{
	r->bits >>= n;
	r->nbits -= n;
}

static inline uint32_t
bits_get(struct bitreader *r, int n)
{
	uint32_t v = bits_peek(r) & ((1u << n) - 1);

	bits_skip(r, n);
	return v;
}

/* Whether more bits were used than there are */
static inline int
bits_overrun(const struct bitreader *r)
{
	return (uint64_t)r->pos * 8 - r->nbits > r->limit;
}

/* Bits are written least significant first, as deflate and WebP do */
struct bitwriter {
	uint8_t *buf;
	size_t len, size;
	uint64_t acc;
	int nbits;
};

void bits_put(struct bitwriter *, uint32_t, int);
void bits_align(struct bitwriter *);

/* Lengths of an optimal prefix code with at most maxbits, up to 15 */
void prefix_lengths(const uint32_t *freq, int n, int maxbits,
    uint8_t *lengths);

/*
 * Code lengths as the symbols 0 to 18 of deflate and WebP, the extra bits
 * of 16, 17 and 18 are above the lowest 5 bits.  Returns their number.
 */
int length_symbols(const uint8_t *lengths, int n, uint16_t *syms);

/* Canonical prefix codes of at most 15 bits, bit reversed for writing */
void prefix_codes(const uint8_t *lengths, int n, uint16_t *codes);

/* Compresses len bytes into a new zlib stream of *outlen bytes */
uint8_t *zlib_deflate(const uint8_t *, size_t len, size_t *outlen);

#endif /* DEFLATE_H */
