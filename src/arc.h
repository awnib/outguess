/*
 * Arc4 random number generator for OpenBSD.
 */

#ifndef ARC_H
#define ARC_H

#include <stddef.h>
#include <stdint.h>

struct arc4_stream {
	uint8_t i;
	uint8_t j;
	uint8_t s[256];
};

/* Key stream */

uint8_t arc4_getbyte(struct arc4_stream *as);
uint32_t arc4_getword(struct arc4_stream *as);
void arc4_addrandom(struct arc4_stream *as, const uint8_t *dat, int datlen);
void arc4_initkey(struct arc4_stream *as, const char *type,
    const uint8_t *key, size_t keylen);

#endif /* ARC_H */
