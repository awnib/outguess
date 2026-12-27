/* File:    golay23.c
 * Title:   Encoder/decoder for a binary (23,12,7) Golay code
 * Author:  Robert Morelos-Zaragoza (robert@spectra.eng.hawaii.edu)
 * Date:    August 1994
 *
 * The binary (23,12,7) Golay code is an example of a perfect code, that is,
 * the number of syndromes equals the number of correctable error patterns.
 * The minimum distance is 7, so all error patterns of Hamming weight up to
 * 3 can be corrected. The total number of these error patterns is:
 *
 *       Number of errors         Number of patterns
 *       ----------------         ------------------
 *              0                         1
 *              1                        23
 *              2                       253
 *              3                      1771
 *                                     ----
 *    Total number of error patterns = 2048 = 2^{11} = number of syndromes
 *                                               --
 *                number of redundant bits -------^
 *
 * Because of its relatively low length (23), dimension (12) and number of
 * redundant bits (11), the binary (23,12,7) Golay code can be encoded and
 * decoded simply by using look-up tables. The program below uses a 16K
 * encoding table and an 8K decoding table.
 *
 * For more information, suggestions, or other ideas on implementing error
 * correcting codes, please contact me at (I'm temporarily in Japan, but
 * below is my U.S. address):
 *
 *                    Robert Morelos-Zaragoza
 *                    770 S. Post Oak Ln. #200
 *                      Houston, Texas 77056
 *
 *             email: robert@spectra.eng.hawaii.edu
 *
 *       Homework: Add an overall parity-check bit to get the (24,12,8)
 *                 extended Golay code.
 */

/* 12-bit of data gets encoded into 23-bit of something. */

#include "golay.h"

#define X22             0x00400000   /* vector representation of X^{22} */
#define X11             0x00000800   /* vector representation of X^{11} */
#define MASK12          0xfffff800   /* auxiliary vector for testing */
#define GENPOL          0x00000c75   /* generator polinomial, g(x) */

static uint32_t encoding_table[4096], decoding_table[2048];

/*
 * Compute the syndrome corresponding to the given pattern, i.e., the
 * remainder after dividing the pattern (when considering it as the vector
 * representation of a polynomial) by the generator polynomial, GENPOL.
 * In the program this pattern has several meanings: (1) pattern = infomation
 * bits, when constructing the encoding table; (2) pattern = error pattern,
 * when constructing the decoding table; and (3) pattern = received vector, to
 * obtain its syndrome in decoding.
 */
static uint32_t
get_syndrome(uint32_t pattern)
{
	uint32_t aux = X22;

	if (pattern >= X11) {
		while (pattern & MASK12) {
			while (!(aux & pattern))
				aux >>= 1;
			pattern ^= (aux / X11) * GENPOL;
		}
	}
	return pattern;
}

static void
init_golay(void)
{
	/*
	 * An entry to the encoding table is an information vector whose 12
	 * least significant positions are the information bits. The resulting
	 * value is a codeword in the (23,12,7) Golay code: the 12 most
	 * significant bits are information bits and the 11 least significant
	 * bits are redundant bits (systematic encoding).
	 */
	for (uint32_t i = 0; i < 4096; i++)
		encoding_table[i] = i << 11 | get_syndrome(i << 11);

	/*
	 * An entry to the decoding table is a syndrome and the resulting value
	 * is the most likely error pattern. As the code is perfect, the error
	 * patterns of weight 0 to 3 have distinct syndromes and fill the table.
	 */
	for (int i = 0; i < CODEBITS; i++) {
		uint32_t e1 = UINT32_C(1) << i;

		decoding_table[get_syndrome(e1)] = e1;
		for (int j = i + 1; j < CODEBITS; j++) {
			uint32_t e2 = e1 | UINT32_C(1) << j;

			decoding_table[get_syndrome(e2)] = e2;
			for (int k = j + 1; k < CODEBITS; k++) {
				uint32_t e3 = e2 | UINT32_C(1) << k;

				decoding_table[get_syndrome(e3)] = e3;
			}
		}
	}
}

uint32_t
golay_encode(uint32_t data)
{
	if (!encoding_table[1])
		init_golay();
	return encoding_table[data & DATAMASK];
}

/* Corrects up to three errors and returns the 12 information bits */
uint32_t
golay_decode(uint32_t code)
{
	if (!encoding_table[1])
		init_golay();
	code &= CODEMASK;
	return (code ^ decoding_table[get_syndrome(code)]) >>
	    (CODEBITS - DATABITS);
}
