/*
 * Terminal output of OutGuess: aligned status lines, a progress line,
 * warnings and errors.  Colors, Unicode symbols and the progress line are
 * only used when the terminal supports them.
 */

#ifndef UI_H
#define UI_H

#include <stddef.h>

#if defined(__GNUC__)
#define UI_PRINTF(fmt, args)	__attribute__((format(printf, fmt, args)))
#else
#define UI_PRINTF(fmt, args)
#endif

/* Values of ui_level */
#define UI_ERRORS	-2	/* only errors */
#define UI_WARNINGS	-1	/* errors, warnings and notes */
#define UI_NORMAL	0	/* status lines */
#define UI_VERBOSE	1	/* details, more with higher values */

extern int ui_level;

void ui_init(void);

/* Status lines: a name column, aligned for all names passed to ui_align */
void ui_align(const char *name);
void ui_item(const char *name, const char *fmt, ...) UI_PRINTF(2, 3);
void ui_done(const char *name, const char *fmt, ...) UI_PRINTF(2, 3);
void ui_fail(const char *name, const char *fmt, ...) UI_PRINTF(2, 3);

void ui_detail(const char *fmt, ...) UI_PRINTF(1, 2);
void ui_note(const char *fmt, ...) UI_PRINTF(1, 2);
void ui_warn(const char *fmt, ...) UI_PRINTF(1, 2);

/* A transient line that shows what is going on, removed by ui_clear */
void ui_progress(const char *label, int done, int total, const char *extra);
void ui_tick(void);
void ui_clear(void);

/* File errors are reported for, removed if the program fails */
void ui_context(const char *name);
void ui_partial(const char *path);

char *ui_secret(const char *prompt);
const char *ui_bytes(size_t bytes);
int ui_color(int fd);

#endif /* UI_H */
