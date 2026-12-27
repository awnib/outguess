/*
 * Outguess - Universal Steganograpy Tool
 *
 * Features
 * - preserves frequency count based statistics
 * - multiple data embedding
 * - PRNG driven selection of bits
 * - error correcting encoding
 * - modular architecture for different selection and embedding algorithms
 */

#include "config.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "arc.h"
#include "golay.h"
#include "iterator.h"
#include "outguess.h"
#include "ui.h"

#define STEG_ERR_HEADER		1
#define STEG_ERR_BODY		2
#define STEG_ERR_PERM		3	/* error independant of seed */

#define MAX_DATALEN		0xffff	/* the header stores 16 bits */
#define DEFAULT_KEY		"Default key"

#define HELP_HINT		"see outguess --help"
#define NOT_FOUND_HINT		"check the key, and use -e if the message " \
				"was hidden with -e"

typedef struct stegres {
	int error;		/* Errors during steg embed */
	int changed;		/* Number of changed bits in data */
	int bias;		/* Accumulated bias of changed bits */
} stegres;

typedef struct config {
	int flags;
	int siter;		/* search seeds below, 0 without -i */
	int siterstart;		/* first seed, -1 without -s */
} config;

/* A message to hide */
typedef struct message {
	const char *name;	/* file name, "-" for stdin */
	const char *key;
	uint8_t *data;
	size_t len;
	config cfg;
} message;

/* Exported variables */

int steg_stat;
int steg_foil, steg_foilfail;

/* State of the current embedding, error correction works in CODEBITS blocks */
static struct {
	int count;		/* bits embedded */
	int mis;		/* bits changed */
	int mod;		/* accumulated bias of the changed bits */
	int err_buf[CODEBITS];	/* bits changed in the current block */
	int err_cnt;
	int errors;		/* locked bits we could not change in the block */
	int encoded;		/* bits left in the current block */
} st;

static int steg_data;		/* bits of the original message */

static void *
checked(void *p)
{
	if (p == NULL)
		die("not enough memory");
	return p;
}

void *
checkedmalloc(size_t n)
{
	return checked(malloc(n ? n : 1));
}

void *
checkedcalloc(size_t n, size_t size)
{
	return checked(calloc(n ? n : 1, size ? size : 1));
}

void *
checkedrealloc(void *p, size_t n)
{
	return checked(realloc(p, n ? n : 1));
}

/* "-" stands for stdin and stdout */
static const char *
display(const char *name, const char *std)
{
	return strcmp(name, "-") ? name : std;
}

/*
 * The error correction might allow us to introduce extra errors to
 * avoid modifying data.  Choose to leave bits with high detectability
 * untouched.
 */

static void
steg_adjust_errors(bitmap *bitmap, int flags)
{
	int *buf = st.err_buf;

	/* Stable sort by detectability, highest first */
	for (int i = 1; i < st.err_cnt; i++) {
		int pos = buf[i], k;

		for (k = i; k > 0 &&
		    bitmap->detect[buf[k - 1]] < bitmap->detect[pos]; k--)
			buf[k] = buf[k - 1];
		buf[k] = pos;
	}

	/* Restore the original bits, the receiver corrects them */
	for (int i = 0; i < ERRORBITS - st.errors && i < st.err_cnt; i++) {
		if (flags & STEG_EMBED) {
			write_bit(bitmap->locked, buf[i], 0);
			write_bit(bitmap->bitmap, buf[i],
			    !test_bit(bitmap->bitmap, buf[i]));
		}
		st.mis--;
		st.mod -= bitmap->detect[buf[i]];
	}
}

/* Embeds the lowest bits of data, returns 0 if that is not possible */

static int
steg_embedchunk(bitmap *bitmap, iterator *iter,
    uint32_t data, int bits, int flags)
{
	for (int i = iter->off; bits > 0;
	    bits--, data >>= 1, i = iterator_next(iter)) {
		if (i >= bitmap->bits)
			return 0;

		if ((flags & STEG_ERROR) && !st.encoded) {
			if (st.err_cnt > 0)
				steg_adjust_errors(bitmap, flags);
			st.encoded = CODEBITS;
			st.errors = st.err_cnt = 0;
		}
		st.encoded--;
		st.count++;

		if (test_bit(bitmap->bitmap, i) != (int)(data & 1)) {
			/* Check if we are allowed to change a bit here */
			if (test_bit(bitmap->locked, i)) {
				if (!(flags & STEG_ERROR) ||
				    ++st.errors > ERRORBITS)
					return 0;
				continue;
			}
			st.mis++;
			st.mod += bitmap->detect[i];

			/* Store the bits we changed in error encoding mode */
			if (flags & STEG_ERROR)
				st.err_buf[st.err_cnt++] = i;
		}

		if (flags & STEG_EMBED) {
			write_bit(bitmap->locked, i, 1);
			write_bit(bitmap->bitmap, i, data & 1);
		}
	}

	return 1;
}

/* Length of len bytes of data after encoding */

static int
encoded_len(int len, int flags)
{
	if (!(flags & STEG_ERROR))
		return len;

	len += 3 - len % 3;		/* self describing padding */
	return (len * 8 / DATABITS * CODEBITS + 7) / 8;
}

/* Encodes and encrypts data, *len is updated to the encoded length */

static uint8_t *
encode_data(const uint8_t *data, int *len, struct arc4_stream *as, int flags)
{
	int datalen = *len, enclen = encoded_len(datalen, flags);
	uint8_t *encdata = checkedmalloc(enclen);

	if (flags & STEG_ERROR) {
		uint64_t code = 0;
		int n = 0, length = 0;

		for (int i = 0; i < datalen + 3 - datalen % 3; i += 3) {
			uint32_t tmp = 0;

			/* Self describing padding: 0, 1, 2 after the data */
			for (int k = 0; k < 3; k++)
				tmp |= (uint32_t)(i + k < datalen ?
				    data[i + k] : i + k - datalen) << 8 * k;

			for (int k = 0; k < 2; k++, tmp >>= DATABITS) {
				code |= (uint64_t)golay_encode(tmp) << length;
				for (length += CODEBITS; length >= 8;
				    length -= 8, code >>= 8)
					encdata[n++] = code & 0xff;
			}
		}

		/* Encode the rest */
		if (length > 0)
			encdata[n++] = code & 0xff;
	} else
		memcpy(encdata, data, datalen);

	/* Encryption */
	for (int i = 0; i < enclen; i++)
		encdata[i] ^= arc4_getbyte(as);

	*len = enclen;
	return encdata;
}

/* Decrypts and decodes data in place, returns the decoded length or -1 */

static int
decode_data(uint8_t *data, int len, struct arc4_stream *as, int flags)
{
	int declen, pad, n = 0, in = 0, inbits = 0, outbits = 0;
	uint32_t code = 0, out = 0;

	for (int i = 0; i < len; i++)
		data[i] ^= arc4_getbyte(as);

	if (!(flags & STEG_ERROR))
		return len;

	/* Decoded bytes trail the encoded ones, so this works in place */
	declen = len * DATABITS / CODEBITS;
	while (n < declen) {
		for (; inbits < CODEBITS; inbits += 8)
			code |= (uint32_t)(in < len ? data[in++] : 0) << inbits;
		out |= golay_decode(code) << outbits;
		code >>= CODEBITS;
		inbits -= CODEBITS;
		for (outbits += DATABITS; outbits >= 8 && n < declen;
		    outbits -= 8, out >>= 8)
			data[n++] = out & 0xff;
	}

	pad = declen > 0 ? data[declen - 1] : 0;
	for (int j = 0; j <= pad; j++) {
		if (pad > 2 || pad >= declen || data[declen - 1 - pad + j] != j) {
			ui_detail("decode_data: padding is incorrect: %d", pad);
			return -1;
		}
	}

	declen -= pad + 1;
	ui_detail("Decode: %d data after ECC: %d", len, declen);

	return declen;
}

static stegres
steg_embed(bitmap *bitmap, iterator *iter, struct arc4_stream *as,
    const uint8_t *data, int datalen, uint16_t seed, int flags)
{
	stegres result = { 0 };
	uint8_t header[4] = {
		seed & 0xff, seed >> 8, datalen & 0xff, datalen >> 8
	};
	uint8_t *encbuf;
	int len = sizeof(header);

	st.count = st.mis = st.mod = 0;

	if (flags & STEG_EMBED)
		ui_detail("Embedding data: %d in %d", datalen * 8, bitmap->bits);

	/* Clear error counter */
	st.encoded = st.err_cnt = 0;

	/* Encode the admin data XXX maybe derive another stream */
	encbuf = encode_data(header, &len, as, flags);
	for (int i = 0; i < len; i++) {
		if (!steg_embedchunk(bitmap, iter, encbuf[i], 8, flags)) {
			free(encbuf);

			/* If we use error correction or a bit in the seed
			 * was locked, we can go on, otherwise we have to fail.
			 */
			result.error = (flags & STEG_ERROR) || st.count < 16 ?
			    STEG_ERR_HEADER : STEG_ERR_PERM;
			return result;
		}
	}
	free(encbuf);

	/* Clear error counter again, a new ECC block starts */
	st.encoded = 0;

	iterator_seed(iter, seed);

	for (; datalen > 0; datalen--) {
		iterator_adapt(iter, bitmap, datalen);
		if (!steg_embedchunk(bitmap, iter, *data++, 8, flags)) {
			result.error = STEG_ERR_BODY;
			return result;
		}
	}

	/* Final error adjustion after end */
	if ((flags & STEG_ERROR) && st.err_cnt > 0)
		steg_adjust_errors(bitmap, flags);

	if (flags & STEG_EMBED)
		ui_detail("Bits embedded: %d, changed: %d(%2.1f%%)[%2.1f%%], "
		    "bias: %d, tot: %d, skip: %d",
		    st.count, st.mis,
		    100.0f * st.mis / st.count,
		    100.0f * st.mis / steg_data, /* normalized */
		    st.mod, iter->off, iter->off - st.count);

	result.changed = st.mis;
	result.bias = st.mod;

	return result;
}

static uint8_t
steg_retrbyte(const bitmap *bitmap, iterator *iter)
{
	uint8_t byte = 0;

	for (int i = 0; i < 8; i++, iterator_next(iter)) {
		if (iter->off >= bitmap->bits)
			die_hint(NOT_FOUND_HINT, "no hidden message found");
		byte |= test_bit(bitmap->bitmap, iter->off) << i;
	}

	return byte;
}

static uint8_t *
steg_retrieve(int *len, const bitmap *bitmap, iterator *iter,
    struct arc4_stream *as, int flags)
{
	int datalen = encoded_len(4, flags);
	uint8_t *buf = checkedmalloc(datalen);
	uint16_t seed;

	for (int i = 0; i < datalen; i++)
		buf[i] = steg_retrbyte(bitmap, iter);

	if ((datalen = decode_data(buf, datalen, as, flags)) != 4)
		die_hint(NOT_FOUND_HINT, "no hidden message found");

	seed = buf[0] | buf[1] << 8;
	datalen = buf[2] | buf[3] << 8;
	free(buf);

	ui_detail("Steg retrieve: seed: %d, len: %d", seed, datalen);

	if (datalen > bitmap->bytes) {
		ui_detail("Extracted datalen is too long: %d > %d",
		    datalen, bitmap->bytes);
		die_hint(NOT_FOUND_HINT, "no hidden message found");
	}

	buf = checkedmalloc(datalen);

	iterator_seed(iter, seed);

	for (int i = 0; i < datalen; i++) {
		iterator_adapt(iter, bitmap, datalen - i);
		buf[i] = steg_retrbyte(bitmap, iter);
	}

	*len = datalen;
	return buf;
}

/* The mean and standard deviation of a histogram of values from first on */

static double
spread(const int *hist, int n, int first, double *mean)
{
	double sum = 0, dev = 0;
	int count = 0;

	for (int i = 0; i < n; i++) {
		count += hist[i];
		sum += hist[i] * (first + i);
	}
	*mean = count ? sum / count : 0;
	for (int i = 0; i < n; i++)
		dev += hist[i] * (first + i - *mean) * (first + i - *mean);

	return count > 1 ? sqrt(dev / (count - 1)) : 0;
}

static void
print_change_stats(const int *chstats, int size, int chmin, int chmax)
{
	int count = chmax - chmin + 1, cnt = 0;
	int *chtab = checkedcalloc(count, sizeof(*chtab));
	double mean, dev;

	for (int i = 0; i < size; i++)
		if (chstats[i] > 0) {
			chtab[chstats[i] - chmin]++;
			cnt++;
		}

	dev = spread(chtab, count, chmin, &mean);
	ui_detail("Changed bits. Min: %d, Mean: %f, +- %f, Max: %d",
	    chmin, mean, dev, chmax);

	if (steg_stat > 1)
		for (int i = 0; i < count; i++)
			if (chtab[i])
				ui_detail("%d: %.9f",
				    chmin + i, (double)chtab[i] / cnt);

	free(chtab);
}

/* Returns the seed with the fewest changes, or a negative error */

static int
steg_find(bitmap *bitmap, const iterator *iter, const struct arc4_stream *as,
    const config *cfg, const uint8_t *data, int datalen, const char *label)
{
	int siter = cfg->siter, siterstart = cfg->siterstart;
	int half = datalen * 8 / 2, *chstats = NULL;
	int j = -STEG_ERR_HEADER, changed = -1, chmin = -1, chmax = -1;
	struct arc4_stream tas;
	iterator titer;
	stegres result;
	char best[32] = "";

	/* Only the seed of -s is used without -i, also if it is 0 */
	if (siterstart < 0) {
		siterstart = 0;
		if (!siter)
			siter = DEFAULT_ITER;
	}

	if (siterstart >= siter) {
		/* Use the seed without searching, but make sure it works */
		titer = *iter;
		tas = *as;
		result = steg_embed(bitmap, &titer, &tas,
		    data, datalen, siterstart, cfg->flags);
		return result.error ? -result.error : siterstart;
	}

	/* Collect stats about changed bit */
	if (steg_stat)
		chstats = checkedcalloc(siter - siterstart, sizeof(*chstats));

	ui_detail("Finding best embedding...");

	for (int i = siterstart; i < siter; i++) {
		ui_progress(label, i - siterstart, siter - siterstart, best);

		titer = *iter;
		tas = *as;
		result = steg_embed(bitmap, &titer, &tas,
		    data, datalen, i, cfg->flags);
		/* Seed does not effect any more */
		if (result.error == STEG_ERR_PERM) {
			free(chstats);
			return -result.error;
		} else if (result.error)
			continue;

		if (chstats)
			chstats[i - siterstart] = result.changed;

		if (chmax == -1 || result.changed > chmax)
			chmax = result.changed;
		if (chmin == -1 || result.changed < chmin)
			chmin = result.changed;

		/*
		 * Only count bias, if we do not modifiy many
		 * extra bits for statistical foiling.
		 */
		if (changed == -1 || result.changed + result.bias < changed) {
			changed = result.changed + result.bias;
			j = i;
			snprintf(best, sizeof(best), "best %d changes",
			    result.changed);
			ui_detail("%5d: %5d(%3.1f%%)[%3.1f%%], "
			    "bias %5d(%1.2f), saved: % 5d, total: %5.2f%%",
			    j, result.changed,
			    100.0f * st.mis / st.count,
			    100.0f * st.mis / steg_data,
			    result.bias,
			    (float)result.bias / st.mis,
			    (half - result.changed) / 8,
			    100.0f * st.mis / bitmap->bits);
		}
	}
	ui_progress(label, siter - siterstart, siter - siterstart, best);

	if (chstats && chmax - chmin > 1)
		print_change_stats(chstats, siter - siterstart, chmin, chmax);
	free(chstats);

	ui_detail("Best seed: %d, changes and bias: %d", j, changed);

	return j;
}

/* Reads a file, "-" is stdin, stops early when it has more than limit bytes */

static uint8_t *
read_file(const char *name, size_t limit, size_t *size)
{
	FILE *f = strcmp(name, "-") ? fopen(name, "rb") : stdin;
	uint8_t *buf = NULL;
	size_t len = 0, alloc = 0, n;

	if (f == NULL)
		die("can not open %s: %s", name, strerror(errno));

	do {
		if (len == alloc) {
			alloc = alloc ? 2 * alloc : 65536;
			buf = checkedrealloc(buf, alloc);
		}
		len += n = fread(buf + len, 1, alloc - len, f);
	} while (n > 0 && len <= limit);

	if (ferror(f))
		die("can not read %s: %s", display(name, "stdin"),
		    strerror(errno));
	if (f != stdin)
		fclose(f);

	*size = len;
	return buf;
}

/*
 * The first bit after the header.  Until the seed adapts it, the iterator
 * steps 1 to INIT_SKIPMOD bits at a time, which matters in small images.
 * This only depends on the key, without one it is estimated: the mean plus
 * two standard deviations.
 */

static size_t
header_span(const char *key, int flags)
{
	int n = encoded_len(4, flags) * 8;
	iterator iter;

	if (key == NULL)
		return (n + 1) * (INIT_SKIPMOD + 1) / 2.0 - 1 + 2 * sqrt((n + 1) *
		    (INIT_SKIPMOD * INIT_SKIPMOD - 1) / 12.0);

	iterator_init(&iter, (const uint8_t *)key, strlen(key));
	for (int i = 0; i < n; i++)
		iterator_next(&iter);
	return iter.off;
}

/* Whether a message of len bytes passes the checks before embedding */

static int
fits(const bitmap *bitmap, size_t len, int flags, size_t span)
{
	size_t enclen, correctlen, bits = bitmap->bits;

	if (len == 0 || len > MAX_DATALEN)
		return 0;

	enclen = encoded_len(len, flags);
	correctlen = flags & STEG_ERROR ? enclen / 2 * 8 : enclen * 8;

	/* The data after the header needs some room to spread out */
	return enclen <= MAX_DATALEN &&
	    (!bitmap->maxcorrect || correctlen <= bitmap->maxcorrect) &&
	    bits >= 2 * enclen * 8 &&
	    bits >= span + enclen * 8 * 29 / 20;
}

/* The longest message that fits, for the key if it is known */

static size_t
capacity(const bitmap *bitmap, int flags, const char *key)
{
	size_t lo = 0, hi = MAX_DATALEN, span = header_span(key, flags);

	while (lo < hi) {
		size_t mid = (lo + hi + 1) / 2;

		if (fits(bitmap, mid, flags, span))
			lo = mid;
		else
			hi = mid - 1;
	}

	return lo;
}

static void
check_fits(const bitmap *bitmap, const message *m, const handler *h)
{
	size_t cap = capacity(bitmap, m->cfg.flags, m->key);
	char hint[128];

	if (fits(bitmap, m->len, m->cfg.flags,
	    header_span(m->key, m->cfg.flags)))
		return;

	snprintf(hint, sizeof(hint), "use a larger image%s%s",
	    h == &jpg_handler ? ", a higher JPEG quality with -p" : "",
	    m->cfg.flags & STEG_ERROR ? ", or no -e" : "");
	die_hint(hint, "%s has %s, but the image holds only %s",
	    display(m->name, "stdin"), ui_bytes(m->len), ui_bytes(cap));
}

static int
percent(size_t part, size_t whole)
{
	return whole ? (int)((part * 100 + whole - 1) / whole) : 100;
}

static int
do_embed(bitmap *bitmap, const message *m, const char *key, stegres *result)
{
	struct arc4_stream as, tas;
	iterator iter;
	uint8_t *encdata;
	int enclen, j;
	char label[64];

	/* Initialize random data stream */
	arc4_initkey(&as, "Encryption", (const uint8_t *)key, strlen(key));
	tas = as;

	iterator_init(&iter, (const uint8_t *)key, strlen(key));

	/* Encode the data for us */
	steg_data = m->len * 8;
	enclen = m->len;
	encdata = encode_data(m->data, &enclen, &tas, m->cfg.flags);

	ui_detail("Encoded '%s'%s: %d bits, %d bytes",
	    display(m->name, "stdin"),
	    m->cfg.flags & STEG_ERROR ? " with ECC" : "", enclen * 8, enclen);

	snprintf(label, sizeof(label), "hiding %s", display(m->name, "stdin"));
	j = steg_find(bitmap, &iter, &as, &m->cfg, encdata, enclen, label);
	if (j >= 0)
		*result = steg_embed(bitmap, &iter, &as, encdata, enclen, j,
		    m->cfg.flags | STEG_EMBED);

	free(encdata);

	return j;
}

/* Tries the key and then up to derive keys with a number appended */

static int
embed_derived(bitmap *bitmap, const message *m, int derive, stegres *result)
{
	size_t size = strlen(m->key) + 12;
	char *derivekey = checkedmalloc(size);
	int j = -1;

	for (int i = 0; i <= derive && j < 0; i++) {
		if (i == 0)
			snprintf(derivekey, size, "%s", m->key);
		else
			snprintf(derivekey, size, "%s%d", m->key, i);

		j = do_embed(bitmap, m, derivekey, result);
		if (j >= 0 && i > 0)
			ui_note("%s is hidden with a derived key, "
			    "reveal it with the key followed by %d",
			    display(m->name, "stdin"), i);
	}

	free(derivekey);
	return j;
}

/* Restores frequency count statistics changed by the embedding */

static void
foil(bitmap *bitmap)
{
	int offset[MAX_SEEK] = { 0 };
	double mean, dev;

	steg_foil = steg_foilfail = 0;

	for (int i = 0; i < bitmap->bits; i++) {
		int n;

		if (!test_bit(bitmap->locked, i) ||
		    test_bit(bitmap->bitmap, i) == (bitmap->data[i] & 1))
			continue;

		n = bitmap->preserve(bitmap, i);
		if (n >= 0) {
			/* Actual modificaton */
			n = abs(n - i);
			offset[(n > MAX_SEEK ? MAX_SEEK : n) - 1]++;
		}
	}

	/* Indicates that we are done with the image */
	bitmap->preserve(bitmap, bitmap->bits);

	dev = spread(offset, MAX_SEEK, 1, &mean);
	ui_detail("Foiling statistics: "
	    "corrections: %d, failed: %d, offset: %f +- %f",
	    steg_foil, steg_foilfail, mean, dev);
}

static uint8_t *
retrieve(int *len, const bitmap *bitmap, const char *key, int flags)
{
	struct arc4_stream as, tas;
	iterator iter;
	uint8_t *data;

	/* Initialize random data stream */
	arc4_initkey(&as, "Encryption", (const uint8_t *)key, strlen(key));
	tas = as;

	iterator_init(&iter, (const uint8_t *)key, strlen(key));

	data = steg_retrieve(len, bitmap, &iter, &as, flags);
	if ((*len = decode_data(data, *len, &tas, flags)) < 0)
		die_hint(NOT_FOUND_HINT, "no hidden message found");

	return data;
}

/* The key from -k, typed in on a terminal, or the default key */

static const char *
get_key(const char *key, const char *name, int embed)
{
	char prompt[96];
	char *typed, *again;

	if (key != NULL)
		return key;

	if (isatty(STDIN_FILENO) && isatty(STDERR_FILENO)) {
		if (name)
			snprintf(prompt, sizeof(prompt), "key for %s:", name);
		else
			snprintf(prompt, sizeof(prompt), "key:");

		if ((typed = ui_secret(prompt)) != NULL && *typed) {
			if (embed && (again = ui_secret("repeat the key:"))) {
				if (strcmp(typed, again))
					die("the keys do not match");
				free(again);
			}
			return typed;
		}
		free(typed);
	}

	if (embed)
		ui_warn("no key given, anyone can reveal %s with the default key",
		    name);
	return DEFAULT_KEY;
}

/* Reads a message, and asks for its key when it is hidden */

static void
read_message(message *m, int embed)
{
	const char *name = display(m->name, "stdin");

	ui_align(name);
	if (embed)
		m->key = get_key(m->key, name, 1);
	m->data = read_file(m->name, MAX_DATALEN, &m->len);
	if (m->len == 0)
		die("%s is empty, there is nothing to hide", name);
	if (m->len > MAX_DATALEN)
		die_hint("OutGuess hides at most 65535 bytes, "
		    "compress the message first", "%s is too large", name);
}

static FILE *
open_output(const char *name, int binary)
{
	FILE *f;

	if (!strcmp(name, "-")) {
		if (binary && isatty(STDOUT_FILENO))
			die_hint("name an output file or redirect the output",
			    "will not write binary data to the terminal");
		return stdout;
	}

	if ((f = fopen(name, "wb")) == NULL)
		die("can not create %s: %s", name, strerror(errno));
	ui_partial(name);
	return f;
}

/* Returns the size of the output, or -1 if unknown */

static long
close_output(FILE *f, const char *name)
{
	long size = f == stdout ? -1 : ftell(f);
	int error = ferror(f);

	if (fclose(f) != 0 || error)
		die("can not write %s: %s", display(name, "stdout"),
		    strerror(errno));
	ui_partial(NULL);

	return size;
}

static int
parse_int(const char *arg, int opt, int min, int max)
{
	char *end;
	long val;

	errno = 0;
	val = strtol(arg, &end, 10);
	if (errno || end == arg || *end || val < min || val > max)
		die("-%c needs a number from %d to %d, not '%s'",
		    opt, min, max, arg);

	return val;
}

/* Control characters could be terminal escape sequences */
static int
is_binary(const uint8_t *data, size_t len)
{
	for (size_t i = 0; i < len; i++)
		if ((data[i] < 0x20 && !memchr("\t\n\r", data[i], 3)) ||
		    data[i] == 0x7f)
			return 1;
	return 0;
}

static const char *
describe(const image *image)
{
	if (image->depth == 1)
		return image->alpha ? "gray+alpha" : "gray";
	return image->alpha ? "RGBA" : "RGB";
}

static void
usage(FILE *f)
{
	fprintf(f,
	    "Usage: outguess [options] -d <message> <image> <output>\n"
	    "       outguess [options] -r <image> [<message>]\n"
	    "       outguess [options] -c <image> [<output>]\n");
}

static void
help(void)
{
	int color = ui_color(STDOUT_FILENO);
	const char *b = color ? "\033[1m" : "", *r = color ? "\033[0m" : "";

	printf("OutGuess %s, hides messages in images\n\n", PACKAGE_VERSION);
	printf("%sUsage%s\n"
	    "  outguess [options] -d <message> <image> <output>  hide\n"
	    "  outguess [options] -r <image> [<message>]         reveal\n"
	    "  outguess [options] -c <image> [<output>]          "
	    "show the capacity\n\n", b, r);
	printf("%sOptions%s\n"
	    "  -k, --key <key>      secret key, asked for on a terminal\n"
	    "  -d, --data <file>    message to hide, - for stdin\n"
	    "  -e, --ecc            error correction, reveal with -e too\n"
	    "  -r, --reveal         reveal a message, to stdout by default\n"
	    "  -c, --capacity       show how much fits, write nothing\n"
	    "  -p, --quality <n>    JPEG quality, 75 to 100 (75)\n"
	    "  -q, --quiet          show only errors\n"
	    "  -v, --verbose        show statistics, repeat for more\n"
	    "  -V, --version        show the version and image formats\n"
	    "  -h, --help           show this help\n\n", b, r);
	printf("%sSecond message%s, for plausible deniability\n"
	    "  -K, -D, -E           -k, -d and -e for the second message\n"
	    "  -x, --derive <n>     try up to n keys derived from -K\n\n",
	    b, r);
	printf("%sTuning%s, capitals for the second message\n"
	    "  -s, -S, --seed <n>   search seeds from n, only n without -i\n"
	    "  -i, -I, --limit <n>  search seeds below n, up to 65535 (256)\n"
	    "  -F -, --no-foil      do not preserve JPEG statistics\n"
	    "  -m, --mark           mark the changed pixels\n"
	    "  -t, --stats          collect statistics, repeat for more\n\n",
	    b, r);
	printf("Reads %s images.\n"
	    "The output format follows the extension, - is stdin or "
	    "stdout.\n", format_list());
}

/* The option as typed, for error messages */

static const char *
option_name(const char *arg, int opt)
{
	static char name[64];

	if (arg && !strncmp(arg, "--", 2))
		snprintf(name, sizeof(name), "%.*s",
		    (int)strcspn(arg, "="), arg);
	else
		snprintf(name, sizeof(name), "-%c", opt);
	return name;
}

enum { EMBED, RETRIEVE, CAPACITY, EXTRACT };

#define OPT_NO_FOIL	256

static const struct option options[] = {
	{ "key",	required_argument,	NULL,	'k' },
	{ "data",	required_argument,	NULL,	'd' },
	{ "ecc",	no_argument,		NULL,	'e' },
	{ "reveal",	no_argument,		NULL,	'r' },
	{ "retrieve",	no_argument,		NULL,	'r' },
	{ "capacity",	no_argument,		NULL,	'c' },
	{ "quality",	required_argument,	NULL,	'p' },
	{ "quiet",	no_argument,		NULL,	'q' },
	{ "verbose",	no_argument,		NULL,	'v' },
	{ "version",	no_argument,		NULL,	'V' },
	{ "help",	no_argument,		NULL,	'h' },
	{ "derive",	required_argument,	NULL,	'x' },
	{ "seed",	required_argument,	NULL,	's' },
	{ "limit",	required_argument,	NULL,	'i' },
	{ "no-foil",	no_argument,		NULL,	OPT_NO_FOIL },
	{ "mark",	no_argument,		NULL,	'm' },
	{ "stats",	no_argument,		NULL,	't' },
	{ NULL,		0,			NULL,	0 }
};

/*
 * Whether getopt_long complained about a long option: it sets optopt to 0
 * for unknown ones, and to the value of one given an argument it does not
 * take.
 */
static int
long_option_error(int opt)
{
	for (const struct option *o = options; o->name; o++)
		if (opt == 0 || o->val == opt)
			return 1;
	return 0;
}

int
main(int argc, char **argv)
{
	const char *progname = argv[0], *base = strrchr(argv[0], '/');
	const char *inname = "-", *outname = "-", *param = NULL, *in, *out;
	message m1 = { .cfg.siterstart = -1 }, m2 = { .cfg.siterstart = -1 };
	int ch, mode = EMBED, derive = 0, mark = 0, foiling = 1;
	int quiet = 0, verbose = 0, status = 0;
	const handler *srch, *dsth = NULL;
	bitmap bitmap;	/* Extracted bits that we may modify */
	image *image;
	uint8_t *buf;
	size_t len;
	char info[128], label[64];

	ui_init();

	if (!strcmp(base ? base + 1 : progname, "outguess-extract"))
		mode = EXTRACT;

	opterr = 0;
	while ((ch = getopt_long(argc, argv,
	    ":hVk:d:es:i:K:D:ES:I:x:rcp:F:mtqv", options, NULL)) != -1) {
		/* Capitals are the options of the second message */
		message *m = ch >= 'a' ? &m1 : &m2;

		switch (ch) {
		case 'h':
			help();
			return 0;
		case 'V':
			printf("outguess %s\nformats: %s\n", PACKAGE_VERSION,
			    format_list());
			return 0;
		case 'k':
		case 'K':
			m->key = optarg;
			break;
		case 'd':
		case 'D':
			m->name = optarg;
			break;
		case 'e':
		case 'E':
			m->cfg.flags |= STEG_ERROR;
			break;
		case 's':
		case 'S':
			m->cfg.siterstart = parse_int(optarg, ch, 0, 65535);
			break;
		case 'i':
		case 'I':
			m->cfg.siter = parse_int(optarg, ch, 0, 65535);
			break;
		case 'x':
			derive = parse_int(optarg, ch, 0, INT_MAX - 1);
			break;
		case 'r':
			if (mode != EXTRACT)
				mode = RETRIEVE;
			break;
		case 'c':
			mode = CAPACITY;
			break;
		case 'p':
			param = optarg;
			break;
		case 'F':
			foiling = optarg[0] != '-';
			break;
		case OPT_NO_FOIL:
			foiling = 0;
			break;
		case 'm':
			mark = 1; /* Mark bytes we modified with 255 */
			break;
		case 't':
			steg_stat++;
			break;
		case 'q':
			quiet = 1;
			break;
		case 'v':
			verbose++;
			break;
		case ':':
			die_hint(HELP_HINT, "%s needs a value",
			    option_name(argv[optind - 1], optopt));
		default:
			/*
			 * An unknown short option can be in the middle of an
			 * argument, which optind has not passed yet.
			 */
			if (!long_option_error(optopt))
				die_hint(HELP_HINT, "unknown option -%c",
				    optopt);
			die_hint(HELP_HINT, optopt ? "%s does not take a value" :
			    "unknown option %s",
			    option_name(argv[optind - 1], optopt));
		}
	}

	argc -= optind;
	argv += optind;

	ui_level = quiet ? UI_ERRORS : verbose > 0 ? verbose :
	    steg_stat ? UI_VERBOSE : UI_NORMAL;

	if (argc > 2)
		die_hint(HELP_HINT, "too many arguments");
	if (argc > 0)
		inname = argv[0];
	if (argc > 1)
		outname = argv[1];

	if (!strcmp(inname, "-") && isatty(STDIN_FILENO)) {
		if (optind == 1) {
			usage(stderr);
			fprintf(stderr, "\nRun outguess --help for more.\n");
			return 1;
		}
		die_hint("outguess -d <message> <image> <output>",
		    "no image given");
	}

	if (mode == EMBED) {
		if (m1.name == NULL)
			die_hint("outguess -d <message> <image> <output>",
			    "no message given, name it with -d");
		if (m2.key && m2.name == NULL)
			die("-K needs a second message, name it with -D");
		if (m2.name && m2.key == NULL &&
		    !(isatty(STDIN_FILENO) && isatty(STDERR_FILENO)))
			die("-D needs a key for the second message, "
			    "set it with -K");
	}
	if ((mode == EMBED || mode == CAPACITY) && (!strcmp(inname, "-") +
	    (m1.name && !strcmp(m1.name, "-")) +
	    (m2.name && !strcmp(m2.name, "-"))) > 1)
		die("only one of the image and the messages can come from stdin");

	/* Writing to stdout, like a filter, shows only problems */
	if (!quiet && !verbose && !steg_stat && mode != CAPACITY &&
	    !strcmp(outname, "-"))
		ui_level = UI_WARNINGS;

	in = display(inname, "stdin");
	out = display(outname, "stdout");
	ui_align(in);

	/* Fail early on unknown output formats and missing messages */
	if ((mode == EMBED || mode == CAPACITY) && strcmp(outname, "-"))
		dsth = format_for_name(outname);

	ui_align(out);
	if (mode == EMBED || (mode == CAPACITY && m1.name))
		read_message(&m1, mode == EMBED);
	if (mode == EMBED && m2.name)
		read_message(&m2, 1);
	if (mode == RETRIEVE)
		m1.key = get_key(m1.key, NULL, 0);

	/* Read the image */
	snprintf(label, sizeof(label), "reading %s", in);
	ui_progress(label, 0, 0, NULL);
	buf = read_file(inname, SIZE_MAX, &len);
	ui_context(in);
	srch = format_detect(buf, len);
	image = srch->read(buf, len);
	ui_context(NULL);
	free(buf);
	snprintf(info, sizeof(info), "%s · %d×%d · %s", srch->name,
	    image->x, image->y, describe(image));

	if (mode == RETRIEVE || mode == EXTRACT) {
		/* When extracting get the bitmap from the source handler */
		srch->get_bitmap(&bitmap, image, STEG_RETRIEVE);
	} else {
		/* When embedding the destination format determines the bits */
		if (dsth == NULL)
			dsth = srch;
		if (param && dsth != &jpg_handler)
			ui_warn("-p only applies to JPEG images");
		dsth->init(param);
		image_convert(image, dsth);

		snprintf(label, sizeof(label), "analyzing %s", in);
		ui_progress(label, 0, 0, NULL);
		dsth->get_bitmap(&bitmap, image, 0);
	}

	if (mode == EXTRACT) {
		/* The number of bits in network byte order, then the bits */
		uint8_t bits[4];
		FILE *fout = open_output(outname, 1);

		put_be32(bits, bitmap.bits);
		fwrite(bits, 1, sizeof(bits), fout);
		fwrite(bitmap.bitmap, 1, bitmap.bytes, fout);
		close_output(fout, outname);
		ui_done(out, "%d bits", bitmap.bits);
	} else if (mode == RETRIEVE) {
		uint8_t *data;
		FILE *fout;
		int datalen;

		ui_item(in, "%s", info);
		ui_detail("Extracting usable bits:   %d bits", bitmap.bits);
		data = retrieve(&datalen, &bitmap, m1.key,
		    m1.cfg.flags & STEG_ERROR);

		fout = open_output(outname, is_binary(data, datalen));
		fwrite(data, 1, datalen, fout);
		close_output(fout, outname);
		free(data);
		ui_done(out, "%s revealed", ui_bytes(datalen));
	} else {
		if (bitmap.bits == 0)
			die("%s has no bits to hide data in", in);

		if (foiling)
			dsth->preserve(&bitmap, -1);
	}

	if (mode == CAPACITY) {
		size_t cap = capacity(&bitmap, 0, m1.key);
		size_t capecc = capacity(&bitmap, STEG_ERROR, m1.key);

		/* The capacity belongs to the output format */
		if (dsth == srch)
			ui_item(in, "%s · capacity %s, %s with -e", info,
			    ui_bytes(cap), ui_bytes(capecc));
		else {
			ui_item(in, "%s", info);
			ui_item(out, "%s · capacity %s, %s with -e",
			    dsth->name, ui_bytes(cap), ui_bytes(capecc));
		}

		if (m1.name == NULL)
			goto done;

		cap = m1.cfg.flags & STEG_ERROR ? capecc : cap;
		if (fits(&bitmap, m1.len, m1.cfg.flags,
		    header_span(m1.key, m1.cfg.flags)))
			ui_done(display(m1.name, "stdin"),
			    "%s fits · %d%% of capacity", ui_bytes(m1.len),
			    percent(m1.len, cap));
		else {
			ui_fail(display(m1.name, "stdin"),
			    "%s does not fit", ui_bytes(m1.len));
			status = 1;
		}
	} else if (mode == EMBED) {
		stegres cumres, tmpres;
		size_t cap = capacity(&bitmap, m1.cfg.flags, m1.key);
		char details[96];
		FILE *fout;
		long size;
		double share;
		int changed;

		ui_item(in, "%s · capacity %s", info, ui_bytes(cap));
		ui_detail("Extracting usable bits:   %d bits", bitmap.bits);
		if (bitmap.maxcorrect)
			ui_detail("Correctable message size: %zu bits, %0.2f%%",
			    bitmap.maxcorrect,
			    (float)100 * bitmap.maxcorrect / bitmap.bits);
		check_fits(&bitmap, &m1, dsth);
		ui_item(display(m1.name, "stdin"), "%s · %d%% of capacity",
		    ui_bytes(m1.len), percent(m1.len, cap));

		if (mark)
			m1.cfg.flags |= STEG_MARK;
		if (do_embed(&bitmap, &m1, m1.key, &cumres) < 0)
			die_hint("try other seeds with -i 1000, or a larger "
			    "image", "could not hide %s",
			    display(m1.name, "stdin"));

		if (m2.name) {
			/* Flags from first configuration are being copied */
			m2.cfg.flags |= m1.cfg.flags & ~STEG_ERROR;

			check_fits(&bitmap, &m2, dsth);
			ui_item(display(m2.name, "stdin"),
			    "%s · second message", ui_bytes(m2.len));
			if (embed_derived(&bitmap, &m2, derive, &tmpres) < 0)
				die_hint("allow derived keys with -x 10, or "
				    "hide less", "could not hide %s in the "
				    "space left", display(m2.name, "stdin"));

			cumres.changed += tmpres.changed;
			cumres.bias += tmpres.bias;
		}

		if (foiling)
			foil(&bitmap);

		ui_detail("Total bits changed: %d (change %d + bias %d)",
		    cumres.changed + cumres.bias,
		    cumres.changed, cumres.bias);
		dsth->put_bitmap(image, &bitmap, m1.cfg.flags);

		snprintf(label, sizeof(label), "writing %s", out);
		ui_progress(label, 0, 0, NULL);
		fout = open_output(outname, 1);
		dsth->write(fout, image);
		size = close_output(fout, outname);

		changed = cumres.changed + (foiling ? steg_foil : 0);
		share = 100.0 * changed / bitmap.bits;
		snprintf(details, sizeof(details), share < 0.1 ?
		    "%d bits changed (<0.1%%)" : "%d bits changed (%.1f%%)",
		    changed, share);
		if (size >= 0)
			ui_done(out, "%s · %s", ui_bytes(size), details);
		else
			ui_done(out, "%s", details);
	}

 done:
	free(m1.data);
	free(m2.data);
	bitmap_free(&bitmap);
	image_free(image);

	return status;
}
