/*
 * The image formats.  Input formats are detected by their content,
 * output formats by the extension of the file name.
 */

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "outguess.h"

static const handler *const handlers[] = {
	&jpg_handler,
	&png_handler,
	&webp_handler,
};

#define NHANDLERS	(sizeof(handlers) / sizeof(handlers[0]))

/* The names or first extensions of the formats, joined by sep */
static const char *
join(char *list, size_t size, int names, const char *sep)
{
	size_t n = 0;

	for (size_t i = 0; i < NHANDLERS; i++)
		n += snprintf(list + n, size - n, "%s%s", i ? sep : "",
		    names ? handlers[i]->name : handlers[i]->extensions[0]);
	return list;
}

/* "JPEG PNG ..." for --version */
const char *
format_list(void)
{
	static char list[128];

	return join(list, sizeof(list), 1, " ");
}

const handler *
format_detect(const uint8_t *buf, size_t len)
{
	char hint[192];

	for (size_t i = 0; i < NHANDLERS; i++)
		if (handlers[i]->detect(buf, len))
			return handlers[i];

	if (len == 0)
		die("the file is empty");
	snprintf(hint, sizeof(hint), "supported are %s", format_list());
	die_hint(hint, "not an image, or an unknown format");
}

/* The format for an output file, NULL if the name has no extension */
const handler *
format_for_name(const char *name)
{
	const char *base = strrchr(name, '/'), *ext;
	char hint[192], list[128];

	base = base ? base + 1 : name;
	if ((ext = strrchr(base, '.')) == NULL || ext == base)
		return NULL;
	ext++;

	for (size_t i = 0; i < NHANDLERS; i++)
		for (const char *const *e = handlers[i]->extensions; *e; e++)
			if (!strcasecmp(ext, *e))
				return handlers[i];

	snprintf(hint, sizeof(hint), "use one of %s",
	    join(list, sizeof(list), 0, ", "));
	die_hint(hint, "unknown image format .%s", ext);
}
