/*
 * Deflate compressed data in zlib streams, RFC 1950 and 1951, as PNG
 * uses it.  The compressor searches hash chains with lazy matching,
 * like zlib at its default level, and picks stored, fixed or dynamic
 * Huffman codes for each block.  It is meant for filtered image data, so
 * like zlib with Z_FILTERED, short matches are left out.
 */

#include "config.h"

#include <stdlib.h>
#include <string.h>

#include "outguess.h"
#include "deflate.h"

#define MAXBITS		15	/* longest Huffman code */
#define NLITLEN		288	/* literal/length symbols, with 2 unused */
#define NDIST		30	/* distance symbols */
#define NCODELEN	19	/* code length symbols */
#define END_BLOCK	256

#define MIN_MATCH	3
#define MAX_MATCH	258
#define WSIZE		32768	/* window */

/* Base values and extra bits of the length and distance symbols */
static const uint16_t len_base[29] = {
	3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
	35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t len_extra[29] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
	3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const uint16_t dist_base[30] = {
	1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
	257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
	8193, 12289, 16385, 24577
};
static const uint8_t dist_extra[30] = {
	0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
	7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* Extra bits of the code length symbols */
static const uint8_t codelen_extra[NCODELEN] = {
	0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 7
};

/* Order of the code length code lengths */
static const uint8_t codelen_order[NCODELEN] = {
	16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

uint32_t
crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
	static uint32_t table[256];

	if (table[1] == 0)
		for (uint32_t n = 0; n < 256; n++) {
			uint32_t c = n;

			for (int k = 0; k < 8; k++)
				c = c & 1 ? 0xedb88320 ^ c >> 1 : c >> 1;
			table[n] = c;
		}

	crc = ~crc;
	while (len--)
		crc = table[(crc ^ *buf++) & 0xff] ^ crc >> 8;
	return ~crc;
}

uint32_t
adler32_update(uint32_t adler, const uint8_t *buf, size_t len)
{
	uint32_t a = adler & 0xffff, b = adler >> 16;

	while (len > 0) {
		/* 5552 bytes can be summed before b overflows */
		size_t n = len < 5552 ? len : 5552;

		len -= n;
		while (n--) {
			a += *buf++;
			b += a;
		}
		a %= 65521;
		b %= 65521;
	}
	return b << 16 | a;
}

/*
 * Decompression
 */

#define FAST_BITS	9

struct huffman {
	uint16_t fast[1 << FAST_BITS];	/* symbol << 4 | length, or 0 */
	uint16_t count[MAXBITS + 1];	/* number of codes of each length */
	uint16_t symbol[NLITLEN];	/* symbols ordered by their code */
};

struct inflate {
	struct bitreader br;
	uint8_t *out;
	size_t size, outpos;
};

static uint32_t
reverse(uint32_t code, int len)
{
	uint32_t r = 0;

	while (len--) {
		r = r << 1 | (code & 1);
		code >>= 1;
	}
	return r;
}

void
bits_put(struct bitwriter *w, uint32_t v, int n)
{
	w->acc |= (uint64_t)v << w->nbits;
	w->nbits += n;
	while (w->nbits >= 8) {
		if (w->len == w->size) {
			w->size = w->size ? 2 * w->size : 4096;
			w->buf = checkedrealloc(w->buf, w->size);
		}
		w->buf[w->len++] = w->acc;
		w->acc >>= 8;
		w->nbits -= 8;
	}
}

void
bits_align(struct bitwriter *w)
{
	bits_put(w, 0, -w->nbits & 7);
}

void
prefix_codes(const uint8_t *lengths, int n, uint16_t *codes)
{
	int count[MAXBITS + 1] = { 0 }, next[MAXBITS + 1];

	for (int i = 0; i < n; i++)
		count[lengths[i]]++;
	next[1] = 0;
	for (int len = 2; len <= MAXBITS; len++)
		next[len] = (next[len - 1] + count[len - 1]) << 1;
	for (int i = 0; i < n; i++)
		codes[i] = lengths[i] ? reverse(next[lengths[i]]++, lengths[i]) : 0;
}

/*
 * Builds the decoding tables for canonical codes of the given lengths.
 * Codes can not be oversubscribed, and only a single code may leave
 * the code incomplete.  A code without symbols fails when used.
 */
static int
huffman_build(struct huffman *h, const uint8_t *lengths, int n)
{
	uint16_t offs[MAXBITS + 2], next[MAXBITS + 1];
	int left = 1, codes = 0;

	memset(h->count, 0, sizeof(h->count));
	memset(h->fast, 0, sizeof(h->fast));
	for (int i = 0; i < n; i++)
		h->count[lengths[i]]++;
	for (int len = 1; len <= MAXBITS; len++) {
		left = 2 * left - h->count[len];
		if (left < 0)
			return -1;
		codes += h->count[len];
	}
	if (left > 0 && !(codes == 1 && h->count[1] == 1) && codes != 0)
		return -1;

	offs[1] = 0;
	for (int len = 1; len <= MAXBITS; len++)
		offs[len + 1] = offs[len] + h->count[len];
	next[1] = 0;
	for (int len = 2; len <= MAXBITS; len++)
		next[len] = (next[len - 1] + h->count[len - 1]) << 1;

	for (int i = 0; i < n; i++) {
		int len = lengths[i];
		uint32_t code;

		if (len == 0)
			continue;
		h->symbol[offs[len]++] = i;
		code = reverse(next[len]++, len);
		if (len <= FAST_BITS)
			for (; code < (1 << FAST_BITS); code += 1 << len)
				h->fast[code] = i << 4 | len;
	}
	return 0;
}

static int
decode(struct inflate *s, const struct huffman *h)
{
	int code = 0, first = 0, index = 0, e;

	bits_peek(&s->br);
	if ((e = h->fast[s->br.bits & ((1 << FAST_BITS) - 1)]) != 0) {
		s->br.bits >>= e & 15;
		s->br.nbits -= e & 15;
		return e >> 4;
	}

	/* Codes longer than FAST_BITS, one bit at a time */
	for (int len = 1; len <= MAXBITS; len++) {
		int count = h->count[len];

		code |= (s->br.bits >> (len - 1)) & 1;
		if (code - count < first) {
			s->br.bits >>= len;
			s->br.nbits -= len;
			return h->symbol[index + (code - first)];
		}
		index += count;
		first = (first + count) << 1;
		code <<= 1;
	}
	return -1;
}

static int
inflate_stored(struct inflate *s)
{
	size_t len;

	/* Go back to the byte boundary */
	s->br.bits >>= s->br.nbits % 8;
	s->br.nbits -= s->br.nbits % 8;
	s->br.pos -= s->br.nbits / 8;
	s->br.bits = 0;
	s->br.nbits = 0;

	if (s->br.pos > s->br.len || s->br.len - s->br.pos < 4)
		return -1;
	len = get_le16(s->br.in + s->br.pos);
	if ((len ^ get_le16(s->br.in + s->br.pos + 2)) != 0xffff)
		return -1;
	s->br.pos += 4;
	if (s->br.len - s->br.pos < len)
		return -1;

	if (len > s->size - s->outpos) {
		memcpy(s->out + s->outpos, s->br.in + s->br.pos, s->size - s->outpos);
		s->outpos = s->size;
		return 1;
	}
	memcpy(s->out + s->outpos, s->br.in + s->br.pos, len);
	s->outpos += len;
	s->br.pos += len;
	return 0;
}

static int
inflate_codes(struct inflate *s, const struct huffman *lencode,
    const struct huffman *distcode)
{
	for (;;) {
		int sym = decode(s, lencode);
		size_t len, dist;

		if (sym < 0 || bits_overrun(&s->br))
			return -1;
		if (sym < 256) {
			if (s->outpos == s->size)
				return 1;
			s->out[s->outpos++] = sym;
			continue;
		}
		if (sym == END_BLOCK)
			return 0;

		sym -= 257;
		if (sym >= 29)
			return -1;
		len = len_base[sym] + bits_get(&s->br, len_extra[sym]);
		sym = decode(s, distcode);
		if (sym < 0 || sym >= NDIST)
			return -1;
		dist = dist_base[sym] + bits_get(&s->br, dist_extra[sym]);
		if (bits_overrun(&s->br) || dist > s->outpos)
			return -1;

		/* Byte by byte, the copy may overlap */
		if (len > s->size - s->outpos) {
			for (; s->outpos < s->size; s->outpos++)
				s->out[s->outpos] = s->out[s->outpos - dist];
			return 1;
		}
		for (; len > 0; len--, s->outpos++)
			s->out[s->outpos] = s->out[s->outpos - dist];
	}
}

static int
inflate_dynamic(struct inflate *s)
{
	struct huffman lencode, distcode;
	uint8_t lengths[NLITLEN + NDIST];
	int nlen, ndist, ncode, n = 0;

	nlen = bits_get(&s->br, 5) + 257;
	ndist = bits_get(&s->br, 5) + 1;
	ncode = bits_get(&s->br, 4) + 4;
	if (nlen > 286 || ndist > NDIST)
		return -1;

	memset(lengths, 0, NCODELEN);
	for (int i = 0; i < ncode; i++)
		lengths[codelen_order[i]] = bits_get(&s->br, 3);
	if (huffman_build(&lencode, lengths, NCODELEN) < 0)
		return -1;

	while (n < nlen + ndist) {
		int sym = decode(s, &lencode), len = 0, repeat;

		if (sym < 0 || bits_overrun(&s->br))
			return -1;
		if (sym < 16) {
			lengths[n++] = sym;
			continue;
		}
		if (sym == 16) {
			if (n == 0)
				return -1;
			len = lengths[n - 1];
			repeat = 3 + bits_get(&s->br, 2);
		} else if (sym == 17)
			repeat = 3 + bits_get(&s->br, 3);
		else
			repeat = 11 + bits_get(&s->br, 7);
		if (n + repeat > nlen + ndist)
			return -1;
		while (repeat--)
			lengths[n++] = len;
	}

	/* The end of block code is required */
	if (lengths[END_BLOCK] == 0)
		return -1;
	if (huffman_build(&lencode, lengths, nlen) < 0 ||
	    huffman_build(&distcode, lengths + nlen, ndist) < 0)
		return -1;
	return inflate_codes(s, &lencode, &distcode);
}

static int
inflate_fixed(struct inflate *s)
{
	static struct huffman lencode, distcode;
	static int built;

	if (!built) {
		uint8_t lengths[NLITLEN];
		int i;

		for (i = 0; i < 144; i++)
			lengths[i] = 8;
		for (; i < 256; i++)
			lengths[i] = 9;
		for (; i < 280; i++)
			lengths[i] = 7;
		for (; i < NLITLEN; i++)
			lengths[i] = 8;
		huffman_build(&lencode, lengths, NLITLEN);
		/* With the 2 unused distances the code is complete */
		for (i = 0; i < 32; i++)
			lengths[i] = 5;
		huffman_build(&distcode, lengths, 32);
		built = 1;
	}
	return inflate_codes(s, &lencode, &distcode);
}

int
zlib_inflate(const uint8_t *in, size_t len, uint8_t *out, size_t *size)
{
	struct inflate s = { { in, len, 2, 0, (uint64_t)len * 8, 0 }, out, *size, 0 };
	int last, ret;

	*size = 0;
	/* Deflate with at most a 32K window, without preset dictionary */
	if (len < 2 || (in[0] & 0x0f) != 8 || in[0] >> 4 > 7 ||
	    (in[0] << 8 | in[1]) % 31 != 0 || in[1] & 0x20)
		return -1;

	do {
		last = bits_get(&s.br, 1);
		switch (bits_get(&s.br, 2)) {
		case 0:
			ret = inflate_stored(&s);
			break;
		case 1:
			ret = inflate_fixed(&s);
			break;
		case 2:
			ret = inflate_dynamic(&s);
			break;
		default:
			ret = -1;
		}
		if (ret == 0 && bits_overrun(&s.br))
			ret = -1;
		*size = s.outpos;
		if (ret != 0)
			/* Stopped because out is full, or damaged */
			return ret > 0 || s.outpos == s.size ? 0 : -1;
	} while (!last);

	/* The checksum, but only if it is there */
	s.br.pos -= s.br.nbits / 8;
	if (s.br.pos <= s.br.len && s.br.len - s.br.pos >= 4 &&
	    get_be32(s.br.in + s.br.pos) != adler32_update(1, out, s.outpos))
		return -1;
	return 0;
}

/*
 * Compression
 */

#define HASH_BITS	15
#define MAX_CHAIN	128	/* candidates for a match */
#define GOOD_LENGTH	8	/* search less after a match this long */
#define NICE_LENGTH	128	/* stop the search at a match this long */
#define MAX_LAZY	16	/* no lazy search after a match this long */
#define FILTERED	5	/* matches up to this long are not worth it */
#define BLOCK_SYMBOLS	16384

struct deflate {
	const uint8_t *in;
	size_t len, pos;
	int32_t head[1 << HASH_BITS], prev[WSIZE];

	/* The current block, emitted is where its symbols end */
	uint16_t lit[BLOCK_SYMBOLS];	/* literal or match length */
	uint16_t dist[BLOCK_SYMBOLS];	/* match distance, 0 for literals */
	int nsym;
	size_t start, emitted;

	struct bitwriter w;
};

static uint8_t len_sym[MAX_MATCH + 1], dist_sym[WSIZE + 1];

/*
 * Symbols sorted by frequency are joined into a tree, the deepest leaves
 * are then lifted to maxbits and the lengths reassigned by frequency.
 */
void
prefix_lengths(const uint32_t *freq, int n, int maxbits, uint8_t *lengths)
{
	int *sym = checkedmalloc(5 * n * sizeof(*sym)), *parent = sym + n;
	int *depth = parent + 2 * n, count[MAXBITS + 1] = { 0 };
	int m = 0, leaf = 0, node, k;
	uint64_t *w = checkedmalloc(2 * n * sizeof(*w));
	int64_t total = 0;

	memset(lengths, 0, n);
	for (int i = 0; i < n; i++)
		if (freq[i]) {
			/* Insertion sort, stable */
			for (k = m++; k > 0 && freq[sym[k - 1]] > freq[i]; k--)
				sym[k] = sym[k - 1];
			sym[k] = i;
		}
	if (m < 2) {
		if (m == 1)
			lengths[sym[0]] = 1;
		free(sym);
		free(w);
		return;
	}

	for (int i = 0; i < m; i++)
		w[i] = freq[sym[i]];
	/* Internal nodes are made in order of weight, a second queue */
	node = m;
	for (k = m; k < 2 * m - 1; k++) {
		int a, b;

		a = leaf < m && (node >= k || w[leaf] <= w[node]) ?
		    leaf++ : node++;
		b = leaf < m && (node >= k || w[leaf] <= w[node]) ?
		    leaf++ : node++;
		w[k] = w[a] + w[b];
		parent[a] = parent[b] = k;
	}
	depth[2 * m - 2] = 0;
	for (k = 2 * m - 3; k >= 0; k--)
		depth[k] = depth[parent[k]] + 1;

	for (int i = 0; i < m; i++)
		count[depth[i] > maxbits ? maxbits : depth[i]]++;
	for (int len = 1; len <= maxbits; len++)
		total += (int64_t)count[len] << (maxbits - len);
	/* Each step keeps the number of leaves and frees one code */
	while (total > (int64_t)1 << maxbits) {
		count[maxbits]--;
		for (int len = maxbits - 1; len > 0; len--)
			if (count[len]) {
				count[len]--;
				count[len + 1] += 2;
				break;
			}
		total--;
	}

	/* The rarest symbols get the longest codes */
	k = 0;
	for (int len = maxbits; len > 0; len--)
		for (int i = 0; i < count[len]; i++)
			lengths[sym[k++]] = len;
	free(sym);
	free(w);
}

/* Lengths for a code that every decoder takes, with at least 2 codes */
static void
block_lengths(const uint32_t *freq, int n, int maxbits, uint8_t *lengths)
{
	uint32_t f[NLITLEN];
	int used = 0;

	memcpy(f, freq, n * sizeof(*f));
	for (int i = 0; i < n; i++)
		used += f[i] != 0;
	for (int i = 0; used < 2; i++)
		if (f[i] == 0) {
			f[i] = 1;
			used++;
		}
	prefix_lengths(f, n, maxbits, lengths);
}

int
length_symbols(const uint8_t *lengths, int n, uint16_t *syms)
{
	int nsyms = 0;

	for (int i = 0; i < n;) {
		int len = lengths[i], run = 1;

		while (i + run < n && lengths[i + run] == len)
			run++;
		i += run;
		if (len == 0) {
			while (run >= 11) {
				int r = run > 138 ? 138 : run;

				syms[nsyms++] = 18 | (r - 11) << 5;
				run -= r;
			}
			if (run >= 3) {
				syms[nsyms++] = 17 | (run - 3) << 5;
				run = 0;
			}
		} else {
			syms[nsyms++] = len;
			run--;
			while (run >= 3) {
				int r = run > 6 ? 6 : run;

				syms[nsyms++] = 16 | (r - 3) << 5;
				run -= r;
			}
		}
		while (run-- > 0)
			syms[nsyms++] = len;
	}
	return nsyms;
}

static void
put_stored(struct deflate *d, int last)
{
	size_t len = d->emitted - d->start;
	const uint8_t *p = d->in + d->start;

	do {
		size_t n = len > 65535 ? 65535 : len;

		len -= n;
		bits_put(&d->w, last && len == 0, 1);
		bits_put(&d->w, 0, 2);
		bits_align(&d->w);
		bits_put(&d->w, n, 16);
		bits_put(&d->w, n ^ 0xffff, 16);
		while (n--)
			bits_put(&d->w, *p++, 8);
	} while (len > 0);
}

static void
put_symbols(struct deflate *d, const uint8_t *litlen, const uint8_t *distlen)
{
	uint16_t litcode[NLITLEN], distcode[NDIST];

	prefix_codes(litlen, NLITLEN, litcode);
	prefix_codes(distlen, NDIST, distcode);
	for (int i = 0; i < d->nsym; i++) {
		int lit = d->lit[i], dist = d->dist[i], s;

		if (dist == 0) {
			bits_put(&d->w, litcode[lit], litlen[lit]);
			continue;
		}
		s = len_sym[lit];
		bits_put(&d->w, litcode[257 + s], litlen[257 + s]);
		bits_put(&d->w, lit - len_base[s], len_extra[s]);
		s = dist_sym[dist];
		bits_put(&d->w, distcode[s], distlen[s]);
		bits_put(&d->w, dist - dist_base[s], dist_extra[s]);
	}
	bits_put(&d->w, litcode[END_BLOCK], litlen[END_BLOCK]);
}

/* Writes the current block with the codes that make it the smallest */
static void
flush_block(struct deflate *d, int last)
{
	uint32_t litfreq[NLITLEN] = { 0 }, distfreq[NDIST] = { 0 };
	uint32_t codefreq[NCODELEN] = { 0 };
	uint8_t litlen[NLITLEN], distlen[NDIST], fixlit[NLITLEN];
	uint8_t fixdist[NDIST], lengths[NLITLEN + NDIST], codelen[NCODELEN];
	uint16_t syms[NLITLEN + NDIST], codecode[NCODELEN];
	uint64_t dynamic, fixed, stored, extra = 0;
	size_t bytes = d->emitted - d->start;
	int nlen = 286, ndist = NDIST, ncode = NCODELEN, nsyms, i;

	for (i = 0; i < d->nsym; i++)
		if (d->dist[i] == 0)
			litfreq[d->lit[i]]++;
		else {
			litfreq[257 + len_sym[d->lit[i]]]++;
			distfreq[dist_sym[d->dist[i]]]++;
			extra += len_extra[len_sym[d->lit[i]]] +
			    dist_extra[dist_sym[d->dist[i]]];
		}
	litfreq[END_BLOCK] = 1;

	block_lengths(litfreq, NLITLEN, MAXBITS, litlen);
	block_lengths(distfreq, NDIST, MAXBITS, distlen);
	while (nlen > 257 && litlen[nlen - 1] == 0)
		nlen--;
	while (ndist > 1 && distlen[ndist - 1] == 0)
		ndist--;
	memcpy(lengths, litlen, nlen);
	memcpy(lengths + nlen, distlen, ndist);
	nsyms = length_symbols(lengths, nlen + ndist, syms);
	for (i = 0; i < nsyms; i++)
		codefreq[syms[i] & 31]++;
	block_lengths(codefreq, NCODELEN, 7, codelen);
	while (ncode > 4 && codelen[codelen_order[ncode - 1]] == 0)
		ncode--;

	for (i = 0; i < NLITLEN; i++)
		fixlit[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
	memset(fixdist, 5, sizeof(fixdist));

	dynamic = 3 + 14 + 3 * ncode + extra;
	fixed = 3 + extra;
	for (i = 0; i < nsyms; i++)
		dynamic += codelen[syms[i] & 31] + codelen_extra[syms[i] & 31];
	for (i = 0; i < NLITLEN; i++) {
		dynamic += (uint64_t)litfreq[i] * litlen[i];
		fixed += (uint64_t)litfreq[i] * fixlit[i];
	}
	for (i = 0; i < NDIST; i++) {
		dynamic += (uint64_t)distfreq[i] * distlen[i];
		fixed += (uint64_t)distfreq[i] * fixdist[i];
	}
	stored = (bytes + (bytes / 65535 + 1) * 5) * 8 + 7;

	if (stored <= dynamic && stored <= fixed)
		put_stored(d, last);
	else if (fixed <= dynamic) {
		bits_put(&d->w, last, 1);
		bits_put(&d->w, 1, 2);
		put_symbols(d, fixlit, fixdist);
	} else {
		bits_put(&d->w, last, 1);
		bits_put(&d->w, 2, 2);
		bits_put(&d->w, nlen - 257, 5);
		bits_put(&d->w, ndist - 1, 5);
		bits_put(&d->w, ncode - 4, 4);
		for (i = 0; i < ncode; i++)
			bits_put(&d->w, codelen[codelen_order[i]], 3);
		prefix_codes(codelen, NCODELEN, codecode);
		for (i = 0; i < nsyms; i++) {
			int s = syms[i] & 31, r = syms[i] >> 5;

			bits_put(&d->w, codecode[s], codelen[s]);
			bits_put(&d->w, r, codelen_extra[s]);
		}
		put_symbols(d, litlen, distlen);
	}

	d->nsym = 0;
	d->start = d->emitted;
}

static void
emit(struct deflate *d, int lit, int dist)
{
	d->lit[d->nsym] = lit;
	d->dist[d->nsym] = dist;
	d->emitted += dist ? lit : 1;
	if (++d->nsym == BLOCK_SYMBOLS)
		flush_block(d, 0);
}

static void
insert(struct deflate *d, size_t pos)
{
	const uint8_t *p = d->in + pos;
	uint32_t h;

	if (d->len - pos < MIN_MATCH)
		return;
	h = ((uint32_t)p[0] << 16 | p[1] << 8 | p[2]) * 2654435761u >>
	    (32 - HASH_BITS);
	d->prev[pos % WSIZE] = d->head[h];
	d->head[h] = pos;
}

/* The longest match at pos, if it is longer than len */
static int
longest_match(struct deflate *d, size_t pos, int len, int *dist)
{
	const uint8_t *p = d->in + pos;
	size_t avail = d->len - pos;
	int maxlen = avail < MAX_MATCH ? avail : MAX_MATCH;
	int chain = len >= GOOD_LENGTH ? MAX_CHAIN / 4 : MAX_CHAIN;
	int best = len < MIN_MATCH - 1 ? MIN_MATCH - 1 : len;
	int32_t cand = d->prev[pos % WSIZE];

	if (maxlen < MIN_MATCH)
		return 0;
	while (cand >= 0 && pos - cand < WSIZE && chain-- > 0 &&
	    best < maxlen) {
		const uint8_t *q = d->in + cand;
		int32_t next;

		/* A longer match has to agree at the end of the best one */
		if (q[best] == p[best] && q[best - 1] == p[best - 1] &&
		    q[0] == p[0] && q[1] == p[1]) {
			int l = 2;

			/* Eight bytes at a time while they are there */
			while (l + 8 <= maxlen) {
				uint64_t a, b;

				memcpy(&a, q + l, 8);
				memcpy(&b, p + l, 8);
				if (a != b)
					break;
				l += 8;
			}
			while (l < maxlen && q[l] == p[l])
				l++;
			if (l > best) {
				best = l;
				*dist = pos - cand;
				if (l >= NICE_LENGTH)
					break;
			}
		}
		next = d->prev[cand % WSIZE];
		if (next >= cand)
			break;
		cand = next;
	}
	return best > len && best >= MIN_MATCH ? best : 0;
}

uint8_t *
zlib_deflate(const uint8_t *in, size_t len, size_t *outlen)
{
	struct deflate *d = checkedcalloc(1, sizeof(*d));
	int prev_len = 0, prev_dist = 0, pending = 0;
	uint32_t adler;
	uint8_t *out;

	for (int s = 0; s < 29; s++)
		for (int l = len_base[s]; l < len_base[s] + (1 << len_extra[s]) &&
		    l <= MAX_MATCH; l++)
			len_sym[l] = s;
	for (int s = 0; s < NDIST; s++)
		for (int l = dist_base[s]; l < dist_base[s] + (1 << dist_extra[s]);
		    l++)
			dist_sym[l] = s;

	d->in = in;
	d->len = len;
	memset(d->head, 0xff, sizeof(d->head));
	bits_put(&d->w, 0x9c78, 16);		/* deflate, 32K window, default */

	/* Lazy matching: a match is taken if the next is not longer */
	while (d->pos < len) {
		size_t pos = d->pos;
		int cur_len = 0, cur_dist = 0;

		insert(d, pos);
		if (prev_len < MAX_LAZY)
			cur_len = longest_match(d, pos, prev_len, &cur_dist);
		if (cur_len <= FILTERED)
			cur_len = 0;

		if (prev_len >= MIN_MATCH && cur_len <= prev_len) {
			emit(d, prev_len, prev_dist);
			for (size_t p = pos + 1; p < pos - 1 + prev_len; p++)
				insert(d, p);
			d->pos = pos - 1 + prev_len;
			prev_len = 0;
			pending = 0;
		} else {
			if (pending)
				emit(d, in[pos - 1], 0);
			pending = 1;
			prev_len = cur_len;
			prev_dist = cur_dist;
			d->pos++;
		}
	}
	if (pending)
		emit(d, in[len - 1], 0);
	flush_block(d, 1);
	bits_align(&d->w);
	adler = adler32_update(1, in, len);
	for (int i = 24; i >= 0; i -= 8)
		bits_put(&d->w, adler >> i & 0xff, 8);

	out = d->w.buf;
	*outlen = d->w.len;
	free(d);
	return out;
}
