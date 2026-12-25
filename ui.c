/* ui.c - scrolling output above a fixed status line and prompt
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This file is part of noetty.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>
#include <sys/ioctl.h>
#include <readline/readline.h>
#include <readline/history.h>
#include "verbose.h"
#include "buf.h"
#include "ui.h"

#define HISTORY_MAX	1000
#define INPUT_ROWS	10	// at most, a longer prompt scrolls
#define WAITING_ROWS	3

/* one line of the panel, the panel is everything below the output */
typedef struct row_s {
	buf_t text;
	int width;
} row_t;

static struct {
	struct termios saved, tty;
	void (*on_line)(char*);
	const char *histfile;
	int ready;		// the terminal is ours
	int history, color, in_line;
	int height, width;
	int in_output;		// the cursor is in the output, not in the prompt
	int dirty;		// 2: draw all of the panel
	char *status, *prompt;
	char **waiting;
	size_t nwaiting;
	int answers;		// that the terminal still has to give
	buf_t keys;		// read, but not by readline yet
	row_t *rows;		// the panel as it is on the screen
	int nrows;
	int cur_row, cur_col;	// the cursor in the panel
	char **words;
	size_t nwords;
} ui;

static const char *codes[] = { "2", "1", "3", "4", "9", "31", "32", "33", "36" };

static int cont(const unsigned char *s, const unsigned char *end, int n) {
	if (end - s <= n) return 0;
	for (int i = 1; i <= n; i++) if ((s[i]&0xc0) != 0x80) return 0;
	return 1;
}

/* decode one character of UTF-8, returns its length, *cp is -1 if it is
 * not valid */
static int decode(const char *text, const char *text_end, int *cp) {
	const unsigned char *s = (const unsigned char*)text, *end = (const unsigned char*)text_end;
	int n = (*s >= 0xf0)?3:(*s >= 0xe0)?2:1;

	if (*s < 0x80) {
		*cp = *s;
		return 1;
	}
	if (*s < 0xc2 || *s > 0xf4 || !cont(s, end, n)) {
		*cp = -1;
		return 1;
	}
	*cp = *s & (0x3f>>n);
	for (int i = 1; i <= n; i++) *cp = (*cp<<6)|(s[i]&0x3f);

	return n + 1;
}

/* The model and the output of its tools can contain anything. An escape
 * sequence could write to the clipboard or hide a part of a command that
 * needs approval, so could the characters that change the direction of the
 * text. Returns the length of the character in s, puts what can be printed
 * in out and the number of columns in width */
static int printable(const char *s, const char *end, char out[16], int *width) {
	int cp, n = decode(s, end, &cp), w;

	if (cp < 0) strcpy(out, "?");
	else if (cp < 0x20) sprintf(out, "^%c", cp + 0x40);
	else if (cp == 0x7f) strcpy(out, "^?");
	else if ((cp >= 0x80 && cp < 0xa0) || cp == 0x061c || cp == 0x200b || cp == 0x200e ||
			cp == 0x200f || (cp >= 0x2028 && cp <= 0x202e) ||
			(cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff ||
			(cp >= 0xe0000 && cp <= 0xe007f)) sprintf(out, "<U+%04X>", cp);
	else {
		memcpy(out, s, n);
		out[n] = '\0';
		w = wcwidth(cp);
		*width = w < 0?1:w;
		return n;
	}
	*width = strlen(out);

	return n;
}

/* the panel */

static row_t *add_row(row_t **rows, int *n) {
	if (!(*rows = realloc(*rows, (*n + 1)*sizeof(**rows)))) FATAL("not enough memory");
	memset(*rows + *n, 0, sizeof(**rows));

	buf_add(&(*rows)[*n].text, "", 0);

	return *rows + (*n)++;
}

static void free_rows(row_t *rows, int n) {
	for (int i = 0; i < n; i++) buf_free(&rows[i].text);
	free(rows);
}

/* one line, cut off at the width of the screen */
static void add_line(row_t **rows, int *n, const char *before, const char *s, const char *after) {
	row_t *r = add_row(rows, n);
	const char *end = s + strlen(s);
	char out[16];
	int w;

	if (ui.color) buf_add(&r->text, before, strlen(before));
	while (s < end) {
		if (*s == '\n' || *s == '\t') {
			strcpy(out, " ");
			w = 1;
			s++;
		} else s += printable(s, end, out, &w);
		if (r->width + w >= ui.width) break;
		buf_add(&r->text, out, strlen(out));
		r->width += w;
	}
	if (ui.color) buf_add(&r->text, after, strlen(after));
}

/* the prompt and what is typed, the last column is not used, so that the
 * terminal never wraps a line by itself */
static void add_input(row_t **rows, int *n, int max) {
	row_t *in = NULL, *r;
	const char *prompt = rl_display_prompt?rl_display_prompt:"";
	const char *parts[] = { prompt, rl_line_buffer };
	int nin = 0, row = 0, col = 0, first = 0;

	r = add_row(&in, &nin);
	for (int p = 0; p < 2; p++) {
		const char *s = parts[p], *end = s + strlen(s);
		if (!p && ui.color) buf_printf(&r->text, "\033[1m");
		while (s < end) {
			char out[16];
			int w, len;
			if (p && s - rl_line_buffer == rl_point) {
				row = nin - 1;
				col = r->width;
			}
			if (*s == '\001' || *s == '\002') {
				s++;
				continue;
			}
			if (*s == '\n') {
				r = add_row(&in, &nin);
				s++;
				continue;
			}
			if (*s == '\t') {
				strcpy(out, "    ");
				len = 1;
				w = 4;
			} else len = printable(s, end, out, &w);
			if (r->width + w >= ui.width && r->width) {
				int here = p && s - rl_line_buffer == rl_point;
				r = add_row(&in, &nin);
				if (here) {
					row = nin - 1;
					col = 0;
				}
			}
			buf_add(&r->text, out, strlen(out));
			r->width += w;
			s += len;
		}
		if (!p && ui.color) buf_printf(&r->text, "\033[0m");
	}
	if (rl_point >= rl_end) {
		row = nin - 1;
		col = r->width;
	}

	if (row >= max) first = row - max + 1;
	ui.cur_row = *n + row - first;
	ui.cur_col = col;
	for (int i = 0; i < nin; i++) {
		if (i < first || i >= first + max) buf_free(&in[i].text);
		else {
			r = add_row(rows, n);
			buf_free(&r->text);
			*r = in[i];
		}
	}
	free(in);
}

static void go(int row, int col) {
	printf("\033[%d;%dH", row + 1, col + 1);
}

/* to the place where the output goes on */
static void begin_output(void) {
	if (!ui.ready || ui.in_output) return;
	printf("\033[?25l\0338");
	ui.in_output = 1;
}

static void end_output(void) {
	if (!ui.in_output) return;
	printf("\0337");
	ui.in_output = 0;
}

/* change the size of the panel, the output moves up if it is in the way */
static void set_panel(int n) {
	begin_output();
	if (n > ui.nrows) {
		for (int i = ui.nrows; i < n; i++) printf("\033D");
		printf("\033[%dA", n - ui.nrows);
	}
	end_output();
	// this moves the cursor too
	printf("\033[1;%dr", ui.height - n);
	for (int i = n; i < ui.nrows; i++) {
		go(ui.height - i - 1, 0);
		printf("\033[K");
	}
}

static void draw_row(int row, const row_t *r) {
	go(row, 0);
	fwrite(r->text.data, 1, r->text.len, stdout);
	printf("\033[K");
}

static void draw_panel(void) {
	row_t *rows = NULL;
	int n = 0, all, max = ui.height/3;
	size_t shown = ui.nwaiting;

	if (max > INPUT_ROWS) max = INPUT_ROWS;
	if (max < 1) max = 1;
	if (shown > WAITING_ROWS) shown = WAITING_ROWS;
	if (ui.height < 12) shown = 0;
	for (size_t i = 0; i < shown; i++)
		add_line(&rows, &n, "\033[2m", ui.waiting[i], "\033[0m");
	add_line(&rows, &n, "\033[7m", ui.status?ui.status:"", "\033[0m");
	add_input(&rows, &n, max);

	all = n != ui.nrows || ui.dirty == 2;
	if (n != ui.nrows) set_panel(n);
	// only what changed, that is better for a selection
	for (int i = 0; i < n; i++)
		if (all || strcmp(rows[i].text.data, ui.rows[i].text.data))
			draw_row(ui.height - n + i, &rows[i]);
	free_rows(ui.rows, ui.nrows);
	ui.rows = rows;
	ui.nrows = n;
	ui.dirty = 0;
}

void ui_flush(void) {
	int moved = ui.in_output;

	if (!ui.ready) return;
	end_output();
	if (ui.dirty || moved) {
		if (ui.dirty) {
			printf("\033[?25l");
			draw_panel();
		}
		go(ui.height - ui.nrows + ui.cur_row, ui.cur_col);
		printf("\033[?25h");
	}
	fflush(stdout);
}

/* readline */

static int get_key(FILE *stream) {
	int c;

	if (ui.keys.pos == ui.keys.len) return rl_getc(stream);
	c = (unsigned char)ui.keys.data[ui.keys.pos];
	buf_consume(&ui.keys, 1);

	return c;
}

static void redisplay(void) {
	if (!ui.dirty) ui.dirty = 1;
}

static int redraw(int count, int key) {
	ui.dirty = 2;
	return 0;
}

static int insert_newline(int count, int key) {
	return rl_insert(count, '\n');
}

static char *next_word(const char *text, int state) {
	static size_t i;
	size_t len = strlen(text);

	if (!state) i = 0;
	while (i < ui.nwords) {
		const char *w = ui.words[i++];
		if (!strncmp(w, text, len)) return strdup(w);
	}

	return NULL;
}

/* the first word is a command if it starts with a '/', everything else
 * is completed as a filename by readline */
static char **complete(const char *text, int start, int end) {
	if (start || text[0] != '/') return NULL;

	return rl_completion_matches(text, next_word);
}

static void show_matches(char **matches, int n, int max) {
	ui_newline();
	for (int i = 1; i <= n; i++) ui_printf(DIM, "%s%s", matches[i], i < n?"  ":"\n");
}

static void got_line(char *line) {
	if (line && ui.history && *line) {
		HIST_ENTRY *last = history_length?history_get(history_base + history_length - 1):NULL;
		if (!last || strcmp(last->line, line)) add_history(line);
	}
	ui.dirty = 1;
	(*ui.on_line)(line);
}

/* the terminal */

static void set_tty(const struct termios *t) {
	while (tcsetattr(STDIN_FILENO, TCSADRAIN, t) && errno == EINTR);
}

static void get_size(void) {
	struct winsize w;

	ui.height = 24;
	ui.width = 80;
	if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) && w.ws_row && w.ws_col) {
		ui.height = w.ws_row;
		ui.width = w.ws_col;
	}
	// less makes no sense, and would give a wrong scroll region
	if (ui.height < 5) ui.height = 5;
	if (ui.width < 10) ui.width = 10;
	rl_set_screen_size(ui.height, ui.width);
}

/* start to use the bottom of the screen, the cursor must be at the start of
 * the line where the output will go on */
static void open_panel(void) {
	printf("\0337\033[?2004h");
	free_rows(ui.rows, ui.nrows);
	ui.rows = NULL;
	ui.nrows = ui.in_output = 0;
	ui.dirty = 2;
	ui.ready = 1;
}

static void close_panel(void) {
	if (!ui.ready) return;
	begin_output();
	end_output();
	// the region is the whole screen again, back to the output, the panel is
	// everything below it
	printf("\033[r\0338\033[0m");
	if (ui.in_line) printf("\n");
	printf("\033[J\033[?25h\033[?2004l");
	fflush(stdout);
	ui.in_line = ui.ready = 0;
}

static void at_exit(void) {
	close_panel();
	set_tty(&ui.saved);
}

void ui_init(void (*on_line)(char*), const char *histfile) {
	if (tcgetattr(STDIN_FILENO, &ui.saved)) FATAL_errno("tcgetattr()");
	setlocale(LC_CTYPE, "");
	ui.on_line = on_line;
	ui.histfile = histfile;
	ui.color = !getenv("NO_COLOR") || !*getenv("NO_COLOR");
	atexit(at_exit);

	rl_readline_name = "noetty";
	rl_catch_signals = 0;
	rl_catch_sigwinch = 0;
	rl_change_environment = 0;
	// we show the line ourselves, readline does not know about the panel
	if (!(rl_outstream = fopen("/dev/null", "we"))) FATAL_errno("opening /dev/null");
	rl_getc_function = get_key;
	rl_redisplay_function = redisplay;
	rl_completion_display_matches_hook = show_matches;
	rl_attempted_completion_function = complete;
	rl_variable_bind("enable-bracketed-paste", "on");
	rl_bind_keyseq("\033\r", insert_newline);	// alt-enter
	rl_bind_key('L' & 0x1f, redraw);
	using_history();
	history_comment_char = '#';
	history_write_timestamps = 1;
	history_multiline_entries = 1;
	stifle_history(HISTORY_MAX);
	read_history(histfile);

	get_size();
	rl_callback_handler_install("", got_line);
	open_panel();
}

void ui_free(void) {
	ui_newline();
	close_panel();
	rl_callback_handler_remove();
	set_tty(&ui.saved);
	write_history(ui.histfile);
	clear_history();
	ui_set_commands(NULL, 0);
	ui_set_waiting(NULL, 0);
	free_rows(ui.rows, ui.nrows);
	ui.rows = NULL;
	ui.nrows = 0;
	buf_free(&ui.keys);
	free(ui.status);
	free(ui.prompt);
	ui.status = ui.prompt = NULL;
	fclose(rl_outstream);
	rl_outstream = NULL;
}

void ui_set_commands(char **words, size_t n) {
	for (size_t i = 0; i < ui.nwords; i++) free(ui.words[i]);
	free(ui.words);
	ui.words = words;
	ui.nwords = n;
}

void ui_set_waiting(char **lines, size_t n) {
	for (size_t i = 0; i < ui.nwaiting; i++) free(ui.waiting[i]);
	free(ui.waiting);
	ui.waiting = lines;
	ui.nwaiting = n;
	redisplay();
}

void ui_set_prompt(const char *prompt, int history) {
	if (ui.prompt && !strcmp(prompt, ui.prompt)) return;
	free(ui.prompt);
	ui.prompt = estrdup(prompt);
	ui.history = history;
	rl_set_prompt(ui.prompt);
	redisplay();
}

int ui_typed(void) {
	return rl_end;
}

void ui_clear_line(void) {
	rl_free_line_state();
	rl_callback_sigcleanup();
	rl_replace_line("", 0);
	rl_point = 0;
	redisplay();
}

/* The terminal tells where the cursor is if we ask. The answer comes between
 * the keys, those go to readline. It can be late, therefore we count what we
 * are waiting for. Returns the row or -1 */
static int read_answer(void) {
	char b[32];
	int len = 0, row = -1, col;
	struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };

	while (ui.answers && poll(&p, 1, 300) > 0 && read(STDIN_FILENO, b + len, 1) == 1) {
		len++;
		if (len > 2 && b[len-1] == 'R') {
			b[len] = '\0';
			if (sscanf(b, "\033[%d;%dR", &row, &col) != 2) row = -1;
			ui.answers--;
			len = 0;
		} else if (b[0] != '\033' || (len == 2 && b[1] != '[') ||
				(len > 2 && !strchr("0123456789;", b[len-1])) || len == sizeof(b) - 1) {
			buf_add(&ui.keys, b, len);
			len = 0;
		}
	}
	buf_add(&ui.keys, b, len);

	return row;
}

void ui_input_queued(void) {
	while (ui.keys.pos < ui.keys.len) rl_callback_read_char();
}

void ui_input(void) {
	if (ui.answers) read_answer();
	else rl_callback_read_char();
	ui_input_queued();
}

/* The terminal may have wrapped the lines in another way and moved them. The
 * cursor moved along, it tells where our panel is now. */
void ui_resize(void) {
	int row, height = ui.height, width = ui.width;

	if (!ui.ready) return;
	ui_flush();
	get_size();
	if (height == ui.height && width == ui.width) return;
	printf("\033[6n");
	fflush(stdout);
	ui.answers++;
	if ((row = read_answer()) < 0) row = ui.height;
	row -= ui.cur_col/ui.width;
	for (int i = 0; i < ui.cur_row; i++) row -= 1 + (ui.rows[i].width - 1)/ui.width;
	if (row < 1) row = 1;
	printf("\033[r\033[%d;1H\033[J", row);
	ui.in_line = 0;
	open_panel();
	ui_flush();
}

void ui_suspend(void) {
	struct termios t;

	close_panel();
	tcgetattr(STDIN_FILENO, &t);
	set_tty(&ui.saved);
	kill(getpid(), SIGSTOP);
	// here we are again, the shell printed something
	set_tty(&t);
	get_size();
	printf("\r");
	open_panel();
	ui_flush();
}

/* output */

void ui_newline(void) {
	if (!ui.in_line) return;
	begin_output();
	printf("\n");
	ui.in_line = 0;
}

int ui_text_width(const char *s, size_t len) {
	const char *end = s + len;
	char out[16];
	int w, sum = 0;

	while (s < end) {
		s += printable(s, end, out, &w);
		sum += w;
	}

	return sum;
}

int ui_width(void) {
	return ui.width;
}

void ui_text(style_t style, const char *s, size_t len) {
	const char *end = s + len, *last = end - 1;
	char out[16];
	int w;

	if (!len) return;
	begin_output();
	for (size_t i = 0; i < sizeof(codes)/sizeof(codes[0]) && ui.color; i++)
		if (style & (1u<<i)) printf("\033[%sm", codes[i]);
	while (s < end) {
		if (*s == '\n') {
			printf("\n");
			s++;
		} else if (*s == '\t') putchar(*s++);
		else if (*s == '\r' && s + 1 < end && s[1] == '\n') s++;
		else {
			s += printable(s, end, out, &w);
			fputs(out, stdout);
		}
	}
	if (ui.color && style) fputs("\033[0m", stdout);
	ui.in_line = *last != '\n';
}

void ui_printf(style_t style, const char *fmt, ...) {
	char *s;
	va_list ap;
	int len;

	va_start(ap, fmt);
	if ((len = vasprintf(&s, fmt, ap)) < 0) FATAL("not enough memory to print string");
	va_end(ap);
	ui_text(style, s, len);
	free(s);
}

void ui_status(const char *s) {
	if (ui.status && !strcmp(s, ui.status)) return;
	free(ui.status);
	ui.status = estrdup(s);
	redisplay();
}
