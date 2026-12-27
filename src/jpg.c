/*
 * This file is derived from example.c distributed with the jpeg-6b
 * source distribution. See the JPEG-README file.
 */

#include "config.h"

#include <stdlib.h>
#include <string.h>

#include "outguess.h"
#include "ui.h"
#include "jpeglib.h"
#include "jerror.h"

#define JPG_THRES_MAX	0x25
#define JPG_THRES_LOW	0x04
#define JPG_THRES_MIN	0x03

#define JPEG_READING	0
#define JPEG_WRITING	1

/* Coefficients of 8 bit samples are within +-2047, others are not foiled */
#define DCTENTRIES	4096	/* all values of a coefficient in data */
#define DCTOFF		2048	/* table index of the coefficient 0 */
#define DCT_FOILED(v)	((v) >= -DCTOFF && (v) < DCTOFF)

#define DCTFREQRANGE	5000	/* Number of bits for which the below holds */
#define DCTFREQREDUCE	33	/* Threshold is /REDUCE, 1% for 100 */
#define DCTFREQMIN	2	/* At least 2 coeff in cache */

/* Called by the modified JPEG library for every DCT coefficient */
short steg_use_bit(unsigned short temp);

static int jpeg_state;
static bitmap tbitmap;
static int off;
static int quality = 75;
static int jpeg_eval;
static int eval_cnt;

static int dctmin;
static int dctmax;

static int dctadjust[DCTENTRIES];
static int dctfreq[DCTENTRIES];

static void
init_state(int state, int eval, const bitmap *bitmap)
{
	jpeg_state = state;
	jpeg_eval = eval;
	eval_cnt = 0;

	dctmin = INT16_MAX;
	dctmax = INT16_MIN;

	off = 0;
	if (state == JPEG_WRITING)
		tbitmap = *bitmap;
	else
		memset(&tbitmap, 0, sizeof(tbitmap));
}

static int
preserve_single(bitmap *bitmap, int off, int coeff)
{
	for (int i = off - 1; i >= 0; i--) {
		if (test_bit(bitmap->locked, i) ||
		    test_bit(bitmap->metalock, i) || bitmap->data[i] != coeff)
			continue;

		/* Switch the coefficient to the value that we just replaced */
		bitmap->data[i] = coeff ^ 0x01;
		write_bit(bitmap->bitmap, i, (coeff & 0x01) ^ 0x01);
		write_bit(bitmap->metalock, i, 1);

		if (jpeg_eval)
			fprintf(stderr, "off: %d, i: %d, coeff: %d, data: %d\n",
			    off, i, coeff, bitmap->data[i]);

		return i;
	}

	return -1;
}

/* Prepares foiling and estimates the correctable message size */
static void
preserve_init(bitmap *bitmap)
{
	int a, b;

	if (jpeg_eval)
		fprintf(stderr, "DCT: %d<->%d\n", dctmin, dctmax);

	memset(bitmap->metalock, 0, bitmap->bytes);
	memset(dctadjust, 0, sizeof(dctadjust));
	memset(dctfreq, 0, sizeof(dctfreq));

	/* Calculate coefficent frequencies */
	for (int i = 0; i < bitmap->bits; i++)
		if (DCT_FOILED(bitmap->data[i]))
			dctfreq[bitmap->data[i] + DCTOFF]++;

	a = dctfreq[-1 + DCTOFF];
	b = dctfreq[-2 + DCTOFF];

	if (a < b || a + b == 0) {
		ui_detail("Can not calculate estimate");
		bitmap->maxcorrect = 0;
	} else
		bitmap->maxcorrect = 2 * (int64_t)bitmap->bits * b / (a + b);

	/* Pending threshold based on frequencies */
	for (int i = 0; i < DCTENTRIES; i++) {
		dctfreq[i] = dctfreq[i] / ((float)bitmap->bits / DCTFREQRANGE);
		dctfreq[i] /= DCTFREQREDUCE;
		if (dctfreq[i] < DCTFREQMIN)
			dctfreq[i] = DCTFREQMIN;

		if (jpeg_eval && i - DCTOFF >= dctmin && i - DCTOFF <= dctmax)
			fprintf(stderr, "Foil: %d :< %d\n",
			    i - DCTOFF, dctfreq[i]);
	}
}

static int
preserve_jpg(bitmap *bitmap, int off)
{
	int16_t *data = bitmap->data;
	int i, coeff;

	if (off == -1) {
		bitmap->preserve = preserve_jpg;
		preserve_init(bitmap);
		return -1;
	} else if (off >= bitmap->bits) {
		/* Reached end of image */
		for (i = 0; i < DCTENTRIES; i++)
			for (; dctadjust[i] > 0; dctadjust[i]--)
				if (preserve_single(bitmap, bitmap->bits - 1,
				    i - DCTOFF) != -1)
					steg_foil++;
				else
					steg_foilfail++;
		return -1;
	}

	if (!DCT_FOILED(data[off]))
		return -1;

	/* We need to find this coefficient, and change it to data[off] */
	coeff = data[off] ^ 0x01;

	if (dctadjust[data[off] + DCTOFF]) {
		/* But we are still missing compensation for the opposite */
		dctadjust[data[off] + DCTOFF]--;
		return -1;
	}

	if (dctadjust[coeff + DCTOFF] < dctfreq[coeff + DCTOFF]) {
		dctadjust[coeff + DCTOFF]++;
		return -1;
	}

	if ((i = preserve_single(bitmap, off, coeff)) != -1) {
		steg_foil++;
		return i;
	}

	/* We have one too many of this */
	dctadjust[coeff + DCTOFF]++;

	return -1;
}

static bitmap *
finish_state(void)
{
	bitmap *pbitmap;

	if (jpeg_eval)
		fprintf(stderr, "\n");

	if (jpeg_state != JPEG_READING)
		return NULL;

	tbitmap.bits = off;
	tbitmap.bytes = (off + 7) / 8;

	tbitmap.detect = checkedmalloc(tbitmap.bits);
	tbitmap.metalock = checkedcalloc(tbitmap.bytes, 1);

	for (int i = 0; i < off; i++) {
		int temp = abs(tbitmap.data[i]);

		if (temp >= JPG_THRES_MAX)
			tbitmap.detect[i] = -1;
		else if (temp >= JPG_THRES_LOW)
			tbitmap.detect[i] = 0;
		else if (temp >= JPG_THRES_MIN)
			tbitmap.detect[i] = 1;
		else
			tbitmap.detect[i] = 2;
	}

	pbitmap = checkedmalloc(sizeof(*pbitmap));
	*pbitmap = tbitmap;

	return pbitmap;
}

static void *
grow(void *p, size_t oldsize, size_t newsize)
{
	p = checkedrealloc(p, newsize);
	memset((char *)p + oldsize, 0, newsize - oldsize);
	return p;
}

short
steg_use_bit(unsigned short temp)
{
	/* Coefficients 0 and 1 are not used */
	if ((temp & 0x1) != temp) {
		if (jpeg_state == JPEG_READING) {
			if (off >= tbitmap.bits) {
				int bytes = tbitmap.bytes ? 2 * tbitmap.bytes : 256;

				tbitmap.bitmap = grow(tbitmap.bitmap,
				    tbitmap.bytes, bytes);
				tbitmap.locked = grow(tbitmap.locked,
				    tbitmap.bytes, bytes);
				tbitmap.data = grow(tbitmap.data,
				    tbitmap.bits * sizeof(*tbitmap.data),
				    bytes * 8 * sizeof(*tbitmap.data));
				tbitmap.bytes = bytes;
				tbitmap.bits = bytes * 8;
			}

			write_bit(tbitmap.bitmap, off, temp & 0x1);
			tbitmap.data[off] = (short)temp;

			if ((short)temp < dctmin)
				dctmin = (short)temp;
			if ((short)temp > dctmax)
				dctmax = (short)temp;
		} else if (off < tbitmap.bits)
			temp = (temp & ~0x1) | test_bit(tbitmap.bitmap, off);

		off++;
	}

	if (jpeg_eval) {
		if (eval_cnt % DCTSIZE2 == 0)
			fprintf(stderr, "\n[%d]%.7d: ", jpeg_state, eval_cnt);
		if ((temp & 0x1) != temp)
			fprintf(stderr, "% .3d,", (short)temp);
		eval_cnt++;
	}

	return temp;
}

static void
init_JPEG_handler(const char *parameter)
{
	char *end;
	long q;

	if (parameter) {
		q = strtol(parameter, &end, 10);
		if (end == parameter || *end)
			die_hint("-p sets the JPEG quality, from 75 to 100",
			    "invalid JPEG quality '%s'", parameter);
		quality = q < 75 ? 75 : q > 100 ? 100 : q;
		if (quality != q)
			ui_warn("JPEG quality %s is out of range, using %d",
			    parameter, quality);
	}
	ui_detail("JPEG compression quality set to %d", quality);
}

/* Errors end the program, only the first warning is shown */

static void
jpeg_fail(j_common_ptr cinfo)
{
	char msg[JMSG_LENGTH_MAX];

	(*cinfo->err->format_message)(cinfo, msg);
	die("%s", msg);
}

static void
jpeg_message(j_common_ptr cinfo, int level)
{
	char msg[JMSG_LENGTH_MAX];

	if (level >= 0 || cinfo->err->num_warnings++ > 0)
		return;

	(*cinfo->err->format_message)(cinfo, msg);
	ui_warn("%s", msg);
}

static void
jpeg_progress(j_common_ptr cinfo)
{
	(void)cinfo;
	ui_tick();
}

static struct jpeg_error_mgr *
jpeg_errors(struct jpeg_error_mgr *jerr)
{
	jpeg_std_error(jerr);
	jerr->error_exit = jpeg_fail;
	jerr->emit_message = jpeg_message;
	return jerr;
}

static struct jpeg_progress_mgr progress = { jpeg_progress, 0, 0, 0, 0 };

/* Data source for a file in memory, see jdatasrc.c */

static void
mem_init_source(j_decompress_ptr cinfo)
{
	(void)cinfo;
}

static boolean
mem_fill_input_buffer(j_decompress_ptr cinfo)
{
	static const JOCTET eoi[2] = { 0xff, JPEG_EOI };

	/* Insert a fake EOI marker at the end of a truncated file */
	WARNMS(cinfo, JWRN_JPEG_EOF);
	cinfo->src->next_input_byte = eoi;
	cinfo->src->bytes_in_buffer = sizeof(eoi);

	return TRUE;
}

static void
mem_skip_input_data(j_decompress_ptr cinfo, long n)
{
	struct jpeg_source_mgr *src = cinfo->src;

	if (n <= 0)
		return;
	if ((size_t)n > src->bytes_in_buffer)
		mem_fill_input_buffer(cinfo);
	else {
		src->next_input_byte += n;
		src->bytes_in_buffer -= n;
	}
}

static void
mem_term_source(j_decompress_ptr cinfo)
{
	(void)cinfo;
}

/* Data destination that discards the output, we only need the bits */

static JOCTET dummy_buf[256];

static void
dummy_destination(j_compress_ptr cinfo)
{
	cinfo->dest->next_output_byte = dummy_buf;
	cinfo->dest->free_in_buffer = sizeof(dummy_buf);
}

static boolean
dummy_empty_output_buffer(j_compress_ptr cinfo)
{
	dummy_destination(cinfo);
	return TRUE;
}

static void
dummy_term_destination(j_compress_ptr cinfo)
{
	(void)cinfo;
}

/*
 * Compresses the image, the modified JPEG library hands each coefficient
 * to steg_use_bit().  Without outfile the compressed data is discarded.
 */
static void
compress_JPEG(image *image, FILE *outfile)
{
	static struct jpeg_destination_mgr dummy_dest = {
		NULL, 0, dummy_destination, dummy_empty_output_buffer,
		dummy_term_destination
	};
	struct jpeg_compress_struct cinfo;
	struct jpeg_error_mgr jerr;

	cinfo.err = jpeg_errors(&jerr);
	jpeg_create_compress(&cinfo);
	cinfo.progress = &progress;

	if (outfile)
		jpeg_stdio_dest(&cinfo, outfile);
	else
		cinfo.dest = &dummy_dest;

	cinfo.image_width = image->x;	/* image width and height, in pixels */
	cinfo.image_height = image->y;
	cinfo.input_components = image->depth;	/* # of color components */
	cinfo.in_color_space = image->depth == 1 ? JCS_GRAYSCALE : JCS_RGB;

	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, quality, TRUE /* limit to baseline-JPEG values */);

	jpeg_start_compress(&cinfo, TRUE);

	while (cinfo.next_scanline < cinfo.image_height) {
		JSAMPROW row = &image->img[(size_t)cinfo.next_scanline *
		    image->x * image->depth];

		jpeg_write_scanlines(&cinfo, &row, 1);
	}

	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
}

static void
write_JPEG_file(FILE *outfile, image *image)
{
	compress_JPEG(image, outfile);
	finish_state();
}

/* Adobe applications write inverted CMYK */
static void
cmyk_to_rgb(uint8_t *rgb, const uint8_t *cmyk, int x, int inverted)
{
	for (int i = 0; i < x; i++, cmyk += 4) {
		int k = inverted ? cmyk[3] : 255 - cmyk[3];

		for (int c = 0; c < 3; c++)
			*rgb++ = (inverted ? cmyk[c] : 255 - cmyk[c]) * k / 255;
	}
}

static image *
read_JPEG_file(const uint8_t *buf, size_t len)
{
	struct jpeg_decompress_struct cinfo;
	struct jpeg_error_mgr jerr;
	struct jpeg_source_mgr src = {
		buf, len, mem_init_source, mem_fill_input_buffer,
		mem_skip_input_data, jpeg_resync_to_restart, mem_term_source
	};
	image *image;
	JSAMPROW row;
	int cmyk;

	init_state(JPEG_READING, 0, NULL);

	cinfo.err = jpeg_errors(&jerr);
	jpeg_create_decompress(&cinfo);
	cinfo.src = &src;
	cinfo.progress = &progress;

	/* The memory data source can not suspend, so ignore return values */
	jpeg_read_header(&cinfo, TRUE);
	jpeg_start_decompress(&cinfo);

	cmyk = cinfo.out_color_space == JCS_CMYK;
	if (cinfo.output_components != 1 && cinfo.output_components != 3 &&
	    !cmyk)
		die("JPEG images with %d color components are not supported",
		    cinfo.output_components);

	image = image_new(cinfo.output_width, cinfo.output_height,
	    cmyk ? 3 : cinfo.output_components, 0);
	row = cmyk ? checkedmalloc((size_t)image->x * 4) : NULL;

	while (cinfo.output_scanline < cinfo.output_height) {
		JSAMPROW out = &image->img[(size_t)cinfo.output_scanline *
		    image->x * image->depth];

		if (cmyk) {
			jpeg_read_scanlines(&cinfo, &row, 1);
			cmyk_to_rgb(out, row, image->x,
			    cinfo.saw_Adobe_marker);
		} else
			jpeg_read_scanlines(&cinfo, &out, 1);
	}
	free(row);

	jpeg_finish_decompress(&cinfo);
	jpeg_destroy_decompress(&cinfo);

	image->bitmap = finish_state();

	return image;
}

static void
bitmap_from_jpg(bitmap *dbitmap, image *image, int flags)
{
	bitmap *tmpmap;

	if (flags & STEG_RETRIEVE) {
		tmpmap = image->bitmap;
	} else {
		if (image->bitmap) {
			bitmap_free(image->bitmap);
			free(image->bitmap);
		}

		init_state(JPEG_READING, steg_stat >= 3, NULL);
		compress_JPEG(image, NULL);
		tmpmap = finish_state();
	}

	image->bitmap = NULL;
	*dbitmap = *tmpmap;
	free(tmpmap);
}

static void
bitmap_to_jpg(image *image, bitmap *bitmap, int flags)
{
	(void)image;
	(void)flags;
	init_state(JPEG_WRITING, steg_stat >= 3, bitmap);
}

static int
detect_jpg(const uint8_t *buf, size_t len)
{
	return len >= 3 && buf[0] == 0xff && buf[1] == 0xd8 && buf[2] == 0xff;
}

/* The functions that can be used to handle a JPEG data object */

const handler jpg_handler = {
	"JPEG", { "jpg", "jpeg", "jpe", "jfif", NULL },
	CAP_GRAY, JPEG_MAX_DIMENSION,
	detect_jpg,
	read_JPEG_file,
	write_JPEG_file,
	init_JPEG_handler,
	bitmap_from_jpg,
	bitmap_to_jpg,
	preserve_jpg
};
