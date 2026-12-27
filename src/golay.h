/* Golay (23,12,7) code: corrects up to 3 bit errors in a 23 bit codeword */

#ifndef GOLAY_H
#define GOLAY_H

#include <stdint.h>

#define DATAMASK	0x000fff
#define CODEMASK	0x7fffff

#define DATABITS	12
#define CODEBITS	23
#define ERRORBITS	3

uint32_t golay_encode(uint32_t data);
uint32_t golay_decode(uint32_t code);

#endif /* GOLAY_H */
