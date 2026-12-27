/*
 * Arc4 random number generator for OpenBSD.
 */

#include <string.h>

#include "arc.h"
#include "md5.h"

/*
 * An arc4 stream generator is used for encryption and pseudo-random
 * numbers.
 */

uint8_t
arc4_getbyte(struct arc4_stream *as)
{
	uint8_t si, sj;

	as->i++;
	si = as->s[as->i];
	as->j += si;
	sj = as->s[as->j];
	as->s[as->i] = sj;
	as->s[as->j] = si;
	return as->s[(si + sj) & 0xff];
}

uint32_t
arc4_getword(struct arc4_stream *as)
{
	uint32_t val = 0;

	/* The first byte is the most significant one */
	for (int n = 0; n < 4; n++)
		val = val << 8 | arc4_getbyte(as);
	return val;
}

void
arc4_addrandom(struct arc4_stream *as, const uint8_t *dat, int datlen)
{
	uint8_t si;

	as->i--;
	for (int n = 0; n < 256; n++) {
		as->i++;
		si = as->s[as->i];
		as->j += si + dat[n % datlen];
		as->s[as->i] = as->s[as->j];
		as->s[as->j] = si;
	}
}

void
arc4_initkey(struct arc4_stream *as, const char *type,
    const uint8_t *key, size_t keylen)
{
	MD5_CTX ctx;
	uint8_t digest[16];

	/* Bah, we want bcrypt */
	MD5Init(&ctx);
	MD5Update(&ctx, (const uint8_t *)type, strlen(type));
	MD5Update(&ctx, key, keylen);
	MD5Final(digest, &ctx);

	for (int n = 0; n < 256; n++)
		as->s[n] = n;
	as->i = as->j = 0;
	arc4_addrandom(as, digest, sizeof(digest));
}
