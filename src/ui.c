/*
 * Terminal output of OutGuess.
 *
 * Everything goes to stderr, so that images and messages can be written
 * to stdout.  Colors follow https://no-color.org and FORCE_COLOR, Unicode
 * symbols are replaced with ASCII unless the locale uses UTF-8, and the
 * progress line is only drawn on terminals.
 */

#include "config.h"

#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <langinfo.h>
#include <locale.h>
#include <sys/ioctl.h>
#include <termios.h>

#include "outguess.h"
#include "ui.h"

#define NAME_WIDTH_MAX	24	/* longer names are not aligned */
#define BAR_WIDTH_MAX	20
#define FRAME_SECONDS	0.08	/* spinner speed */
#define DRAW_SECONDS	0.04	/* redraw the progress line at most this often */

#define BOLD	"\033[1m"
#define DIM	"\033[2m"
#define NORMAL	"\033[22m"
#define RED	"\033[31m"
#define GREEN	"\033[32m"
#define YELLOW	"\033[33m"
#define CYAN	"\033[36m"
#define RESET	"\033[0m"

int ui_level = UI_NORMAL;

static int color;		/* escape sequences for colors */
static int live;		/* the progress line can be redrawn */
static int unicode;		/* the locale can show Unicode symbols */
static int namewidth;

static const char *context;	/* the file errors are about */
static const char *volatile partial;	/* output to remove on failure */

static struct {
	char label[64];
	char extra[96];
	int done, total;
	double drawn;		/* when it was drawn last */
} progress;
static volatile sig_atomic_t progress_on;
static double started;

static int tty_fd = -1;		/* echo is off while reading a secret */
static struct termios tty_saved;

/* Symbols and their replacements, " · " separates details */
static const struct {
	const char *utf8, *ascii;
} glyphs[] = {
	{ " · ", ", " },
	{ "×", "x" },
	{ "→", "->" },
	{ "…", "..." },
	{ "–", "-" },
	{ "✓", "+" },
	{ "✗", "x" },
	{ "━", "#" },
	{ "─", "." },
};

static const char *
sty(const char *s)
{
	return color ? s : "";
}

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Number of terminal columns s takes, all our symbols take one */
static int
width(const char *s)
{
	int w = 0;

	for (; *s; s++)
		w += (*s & 0xc0) != 0x80;
	return w;
}

static int
columns(void)
{
	const char *env = getenv("COLUMNS");
#ifdef TIOCGWINSZ
	struct winsize ws;

	if (ioctl(STDERR_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
		return ws.ws_col;
#endif
	return env && atoi(env) > 0 ? atoi(env) : 80;
}

/* Writes s, replacing the symbols the locale can not show */
static void
emit(const char *s)
{
	while (*s) {
		size_t i, n = 0;

		for (i = 0; i < sizeof(glyphs) / sizeof(glyphs[0]); i++)
			if (!strncmp(s, glyphs[i].utf8,
			    n = strlen(glyphs[i].utf8)))
				break;

		if (i == sizeof(glyphs) / sizeof(glyphs[0])) {
			fputc(*s++, stderr);
			continue;
		}

		if (!unicode)
			fputs(glyphs[i].ascii, stderr);
		else if (i == 0)
			fprintf(stderr, " %s·%s ", sty(DIM), sty(NORMAL));
		else
			fputs(glyphs[i].utf8, stderr);
		s += n;
	}
}

static void
vemit(const char *fmt, va_list ap)
{
	char buf[512], *p = buf;
	va_list aq;
	int n;

	va_copy(aq, ap);
	n = vsnprintf(buf, sizeof(buf), fmt, aq);
	va_end(aq);

	if (n >= (int)sizeof(buf) && (p = malloc(n + 1)) != NULL)
		vsnprintf(p, n + 1, fmt, ap);
	emit(p ? p : buf);
	if (p != buf)
		free(p);
}

/* Copies at most w columns of s, shortened with "…" */
static void
shorten(char *dst, const char *s, int w)
{
	int n = 0, dots = unicode ? 1 : 3;

	if (width(s) <= w) {
		strcpy(dst, s);
		return;
	}
	for (; *s && (n < w - dots || (*s & 0xc0) == 0x80); s++) {
		n += (*s & 0xc0) != 0x80;
		*dst++ = *s;
	}
	strcpy(dst, w >= dots ? "…" : "");
}

static void
draw_progress(double t)
{
	static const char *const spinner[] = {
		"⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"
	};
	int frame = (t - started) / FRAME_SECONDS;
	int cols = columns() - 1, used, bar = 0;
	char counts[32] = "", ascii[2] = { "|/-\\"[frame % 4], '\0' };
	char label[sizeof(progress.label) + 4];

	if (progress.total > 0)
		snprintf(counts, sizeof(counts), " %d/%d",
		    progress.done, progress.total);

	/* A line that wraps can not be redrawn */
	shorten(label, progress.label, cols - 2 - width(counts));
	used = 2 + width(label) + width(counts);
	if (*progress.extra && used + 3 + width(progress.extra) <= cols)
		used += 3 + width(progress.extra);
	else
		*progress.extra = '\0';
	if (progress.total > 0) {
		bar = cols - used - 1;
		if (bar > BAR_WIDTH_MAX)
			bar = BAR_WIDTH_MAX;
		if (bar < 6)
			bar = 0;
	}

	/* Hide the cursor, ui_clear shows it again */
	fputs(progress_on ? "\r\033[2K" : "\033[?25l", stderr);
	progress_on = 1;

	fprintf(stderr, "%s%s%s ", sty(CYAN),
	    unicode ? spinner[frame % 10] : ascii, sty(RESET));
	emit(label);

	if (bar > 0) {
		int full = (long)bar * progress.done / progress.total;

		fputc(' ', stderr);
		for (int i = 0; i < bar; i++) {
			if (i == full)
				fputs(sty(DIM), stderr);
			emit(i < full ? "━" : "─");
		}
		fputs(sty(RESET), stderr);
	}

	fputs(counts, stderr);
	if (*progress.extra) {
		emit(" · ");
		emit(progress.extra);
	}
	fflush(stderr);
	progress.drawn = t;
}

/* Starts or updates the progress line, total is 0 if unknown */
void
ui_progress(const char *label, int done, int total, const char *extra)
{
	double t;

	if (!live || ui_level < UI_NORMAL)
		return;

	t = now();
	if (progress_on && done < total && t - progress.drawn < DRAW_SECONDS &&
	    !strcmp(label, progress.label))
		return;

	snprintf(progress.label, sizeof(progress.label), "%s", label);
	snprintf(progress.extra, sizeof(progress.extra), "%s",
	    extra ? extra : "");
	progress.done = done;
	progress.total = total;

	draw_progress(t);
}

/* Keeps the spinner going during long steps */
void
ui_tick(void)
{
	double t;

	if (progress_on && (t = now()) - progress.drawn >= FRAME_SECONDS)
		draw_progress(t);
}

void
ui_clear(void)
{
	if (!progress_on)
		return;
	fputs("\r\033[2K\033[?25h", stderr);
	fflush(stderr);
	progress_on = 0;
}

/* Prints a line above the progress line, which then continues */
static void
begin_line(int *resume)
{
	*resume = progress_on;
	if (progress_on) {
		fputs("\r\033[2K", stderr);
		progress_on = 0;
	}
}

static void
end_line(int resume)
{
	fputc('\n', stderr);
	if (resume) {
		fputs("\033[?25l", stderr);
		progress_on = 1;
		draw_progress(now());
	}
}

void
ui_align(const char *name)
{
	int w = width(name);

	if (w > namewidth && w <= NAME_WIDTH_MAX)
		namewidth = w;
}

static void
status(const char *style, const char *mark, const char *name,
    const char *fmt, va_list ap)
{
	int resume;

	if (ui_level < UI_NORMAL)
		return;

	/* A status line finishes what the progress line showed */
	ui_clear();
	begin_line(&resume);
	fprintf(stderr, "%s", sty(style));
	emit(mark);
	fprintf(stderr, "%s %s", sty(RESET), sty(BOLD));
	emit(name);
	fprintf(stderr, "%s%*s  ", sty(RESET), namewidth > width(name) ?
	    namewidth - width(name) : 0, "");
	vemit(fmt, ap);
	end_line(resume);
}

/* "  name  details" */
void
ui_item(const char *name, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	status("", " ", name, fmt, ap);
	va_end(ap);
}

/* "✓ name  details" */
void
ui_done(const char *name, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	status(GREEN, "✓", name, fmt, ap);
	va_end(ap);
}

/* "✗ name  details" */
void
ui_fail(const char *name, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	status(RED, "✗", name, fmt, ap);
	va_end(ap);
}

/* Statistics for -v, also used by seek_script */
void
ui_detail(const char *fmt, ...)
{
	va_list ap;
	int resume;

	if (ui_level < UI_VERBOSE)
		return;

	begin_line(&resume);
	fprintf(stderr, "    %s", sty(DIM));
	va_start(ap, fmt);
	vemit(fmt, ap);
	va_end(ap);
	fputs(sty(RESET), stderr);
	end_line(resume);
}

static void
message(const char *style, const char *label, const char *fmt, va_list ap)
{
	int resume;

	begin_line(&resume);
	fprintf(stderr, "%s%s%s:%s ", sty(BOLD), sty(style), label, sty(RESET));
	vemit(fmt, ap);
	end_line(resume);
}

void
ui_note(const char *fmt, ...)
{
	va_list ap;

	if (ui_level < UI_WARNINGS)
		return;

	va_start(ap, fmt);
	message(CYAN, "note", fmt, ap);
	va_end(ap);
}

void
ui_warn(const char *fmt, ...)
{
	va_list ap;

	if (ui_level < UI_WARNINGS)
		return;

	va_start(ap, fmt);
	message(YELLOW, "warning", fmt, ap);
	va_end(ap);
}

static void
verror(const char *hint, const char *fmt, va_list ap)
{
	ui_clear();
	fprintf(stderr, "%s%serror:%s ", sty(BOLD), sty(RED), sty(RESET));
	if (context) {
		emit(context);
		fputs(": ", stderr);
	}
	vemit(fmt, ap);
	fputc('\n', stderr);

	if (hint) {
		fprintf(stderr, "%s%shint:%s ", sty(BOLD), sty(CYAN),
		    sty(RESET));
		emit(hint);
		fputc('\n', stderr);
	}
}

void
die(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	verror(NULL, fmt, ap);
	va_end(ap);
	exit(1);
}

void
die_hint(const char *hint, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	verror(hint, fmt, ap);
	va_end(ap);
	exit(1);
}

void
ui_context(const char *name)
{
	context = name;
}

void
ui_partial(const char *path)
{
	partial = path;
}

/* Restores the terminal, only uses async-signal-safe functions */
static void
restore_terminal(void)
{
	static const char show[] = "\r\033[2K\033[?25h";

	if (tty_fd >= 0)
		tcsetattr(tty_fd, TCSAFLUSH, &tty_saved);
	if (progress_on) {
		ssize_t r = write(STDERR_FILENO, show, sizeof(show) - 1);

		(void)r;
		progress_on = 0;
	}
}

static void
on_signal(int sig)
{
	restore_terminal();
	if (partial)
		unlink(partial);
	signal(sig, SIG_DFL);
	raise(sig);
}

/* Removes the partial output when exiting from die() */
static void
on_exit_restore(void)
{
	restore_terminal();
	if (partial)
		unlink(partial);
}

/* Reads a line from the terminal without echo, NULL without a terminal */
char *
ui_secret(const char *prompt)
{
	FILE *tty = fopen("/dev/tty", "r+");
	struct termios t;
	char *line = NULL;
	size_t size = 0;
	ssize_t n;

	if (tty == NULL)
		return NULL;

	ui_clear();
	if (tcgetattr(fileno(tty), &tty_saved) == 0) {
		t = tty_saved;
		t.c_lflag &= ~ECHO;
		tty_fd = fileno(tty);
		tcsetattr(tty_fd, TCSAFLUSH, &t);
	}

	fprintf(tty, "%s%s%s ", ui_color(fileno(tty)) ? BOLD : "", prompt,
	    ui_color(fileno(tty)) ? RESET : "");
	fflush(tty);
	n = getline(&line, &size, tty);

	if (tty_fd >= 0) {
		tcsetattr(tty_fd, TCSAFLUSH, &tty_saved);
		tty_fd = -1;
	}
	fputc('\n', tty);
	fclose(tty);

	if (n < 0) {
		free(line);
		die("no key entered");
	}
	line[strcspn(line, "\r\n")] = '\0';

	return line;
}

/* Human readable size, valid until the fourth call after this one */
const char *
ui_bytes(size_t bytes)
{
	static char buf[4][16];
	static int next;
	char *b = buf[next++ % 4];

	if (bytes < 1024)
		snprintf(b, sizeof(buf[0]), "%zu B", bytes);
	else if (bytes < 1024 * 1024)
		snprintf(b, sizeof(buf[0]), "%.1f KiB", bytes / 1024.0);
	else if (bytes < 1024 * 1024 * 1024)
		snprintf(b, sizeof(buf[0]), "%.1f MiB",
		    bytes / (1024.0 * 1024));
	else
		snprintf(b, sizeof(buf[0]), "%.1f GiB",
		    bytes / (1024.0 * 1024 * 1024));

	return b;
}

/* Whether to use colors on fd */
int
ui_color(int fd)
{
	const char *e, *term = getenv("TERM");

	if ((e = getenv("NO_COLOR")) != NULL && *e)
		return 0;
	if (((e = getenv("FORCE_COLOR")) != NULL && *e && strcmp(e, "0")) ||
	    ((e = getenv("CLICOLOR_FORCE")) != NULL && *e && strcmp(e, "0")))
		return 1;

	return isatty(fd) && !(term && !strcmp(term, "dumb"));
}

void
ui_init(void)
{
	const char *term = getenv("TERM"), *codeset;
	struct sigaction sa;

	setlocale(LC_CTYPE, "");
	codeset = nl_langinfo(CODESET);
	unicode = codeset && (!strcasecmp(codeset, "UTF-8") ||
	    !strcasecmp(codeset, "utf8"));

	color = ui_color(STDERR_FILENO);
	live = isatty(STDERR_FILENO) && !(term && !strcmp(term, "dumb"));
	started = now();

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	atexit(on_exit_restore);
}
