/*
 * Prints statistics about the redundant bits written by outguess-extract:
 * the number of bits as 32 bit integer in network byte order, then the bits.
 */

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>

#include "outguess.h"

#define MAXRUNLEN	25

static void
histogram_simple(const uint8_t *data, int bits)
{
	int one = 0;

	for (int i = 0; i < bits; i++)
		one += test_bit(data, i);

	printf("Bits: %6d\n", bits);
	printf("One:  %6d, %f\n", one, (float)one / bits);
	printf("Zero: %6d, %f\n", bits - one, (float)(bits - one) / bits);
}

static void
histogram_runlen(const uint8_t *data, int bits)
{
	int buckets[MAXRUNLEN] = { 0 }, count = 1;

	for (int i = 1; i <= bits; i++) {
		if (i < bits && test_bit(data, i) == test_bit(data, i - 1)) {
			count++;
			continue;
		}
		buckets[count < MAXRUNLEN ? count : MAXRUNLEN - 1]++;
		count = 1;
	}

	for (int i = 1; i < MAXRUNLEN; i++)
		printf("%3d:  %6d, %f\n", i, buckets[i], (float)buckets[i] / bits);
}

int
main(int argc, char *argv[])
{
	FILE *fin;
	uint8_t hdr[4], *data;
	uint32_t bits;
	size_t bytes;

	if (argc != 2) {
		fprintf(stderr, "%s: <file>\n\n<file> holds the redundant bits "
		    "as written by outguess-extract.\n", argv[0]);
		return 1;
	}

	if ((fin = fopen(argv[1], "rb")) == NULL) {
		perror(argv[1]);
		return 1;
	}

	if (fread(hdr, 1, sizeof(hdr), fin) != sizeof(hdr)) {
		fprintf(stderr, "%s: file is too short\n", argv[1]);
		return 1;
	}

	bits = (uint32_t)hdr[0] << 24 | hdr[1] << 16 | hdr[2] << 8 | hdr[3];
	if (bits == 0 || bits > INT_MAX - 7) {
		fprintf(stderr, "%s: invalid number of bits %lu, "
		    "not written by outguess-extract?\n", argv[1],
		    (unsigned long)bits);
		return 1;
	}

	bytes = (bits + 7) / 8;
	if ((data = malloc(bytes)) == NULL) {
		perror("malloc");
		return 1;
	}

	if (fread(data, 1, bytes, fin) != bytes) {
		fprintf(stderr, "%s: file is too short for %lu bits\n",
		    argv[1], (unsigned long)bits);
		return 1;
	}

	histogram_simple(data, bits);
	histogram_runlen(data, bits);

	free(data);
	fclose(fin);
	return 0;
}
