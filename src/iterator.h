#ifndef ITERATOR_H
#define ITERATOR_H

#include "arc.h"
#include "outguess.h"

#define INIT_SKIPMOD	32
#define DEFAULT_ITER	256

/*
 * The generic iterator
 */

typedef struct iterator {
	struct arc4_stream as;
	uint32_t skipmod;
	int off;		/* Current bit position */
} iterator;

void iterator_init(iterator *, const uint8_t *key, size_t klen);
int iterator_next(iterator *);
void iterator_seed(iterator *, uint16_t);
void iterator_adapt(iterator *, const bitmap *, int);

#endif /* ITERATOR_H */
