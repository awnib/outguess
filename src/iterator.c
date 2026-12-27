#include "iterator.h"

/* Initialize the iterator */

void
iterator_init(iterator *iter, const uint8_t *key, size_t klen)
{
	iter->skipmod = INIT_SKIPMOD;

	arc4_initkey(&iter->as, "Seeding", key, klen);

	iter->off = arc4_getword(&iter->as) % iter->skipmod;
}

/* The next bit in the bitmap we should embed data into */

int
iterator_next(iterator *iter)
{
	iter->off += arc4_getword(&iter->as) % iter->skipmod + 1;

	return iter->off;
}

void
iterator_seed(iterator *iter, uint16_t seed)
{
	uint8_t reseed[2] = { seed & 0xff, seed >> 8 };

	arc4_addrandom(&iter->as, reseed, sizeof(reseed));
}

/* Spread the remaining data over the remaining bits */

void
iterator_adapt(iterator *iter, const bitmap *bitmap, int datalen)
{
	int left = bitmap->bits - iter->off, fade = bitmap->bits / 32;

	/* Slowly fade skip out at the end of the picture */
	iter->skipmod = left <= 0 ? 0 :
	    (left > fade ? 2 : 2 - (fade - left) / (float)fade) *
	    left / (8 * datalen);

	/* Never divide by zero; callers detect running out of bits */
	if (iter->skipmod == 0)
		iter->skipmod = 1;
}
