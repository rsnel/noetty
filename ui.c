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
#include <time.h>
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
#define TAIL_MIN	(128*1024)	// bytes of output that we remember, at least
#define QUIET_TIME	0.1	// seconds without a resize, before we draw again
#define SETTLE_TIME	0.1	// seconds, the terminal has seen what we wrote before that
#define TMUX_TIME	0.4	// the same in tmux
#define ANSWER_TIME	300	// ms, for the terminal to tell where the cursor is

/* one line of the panel, the panel is everything below the output */
typedef struct row_s {
	buf_t text;
	int width;
} row_t;

static struct {
	struct termios saved, tty;
	void (*on_line)(char*);
	char *(*paste)(const char*);
	char *insert;		// for the next line
	const char *histfile;
	int ready;		// the terminal is ours
	int history, color, in_line;
	int height, width;	// what we use, not smaller than what we need
	int real_height, real_width;
	int old_width;		// of the last time that we knew what was where
	buf_t tail;		// the last part of the output, as it was printed
	int trimmed;		// the tail is not all of it
	size_t line_len;	// length of the last line in tail
	size_t line_shown;	// the part of that line that is on the screen
	size_t recent[2];	// this much was printed since recent_since, and
	double recent_since;	// in at least one settle_time() before that too
	size_t held;		// this much of tail waits until the resize is over
	int newlines;		// at the end of the output
	int out_row, out_col;	// where the output goes on
	int tmux;		// tells us about a new size too late
	int no_reflow;		// this terminal does not wrap old lines again
	int retries;
	int resizing, unsure;	// unsure: something we wrote was still on its way
	int max_height, max_width;	// while we were unsure
	double resize_since, write_since;
	int in_output;		// the cursor is in the output, not in the prompt
	int dirty;		// 2: draw all of the panel
	char *status, *prompt;
	char **waiting;
	size_t nwaiting;
	int answers;		// that the terminal still has to give
	buf_t keys;		// read, but not by readline yet
	row_t *rows;		// the panel as it is on the screen
	int nrows;
	int top;		// the row where the panel starts, just below the output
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

static double now(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

/* follow the cursor through text that we printed, on a screen with this
 * width; the row can become larger than the screen */
static void follow(const char *s, size_t len, int width, int *row, int *col) {
	const char *end = s + len;
	char out[16];
	int w;

	while (s < end) {
		if (*s == '\033') {
			// only colours
			while (s < end && *s != 'm') s++;
			s++;
		} else if (*s == '\n') {
			(*row)++;
			*col = 0;
			s++;
		} else if (*s == '\t') {
			*col = (*col|7) + 1;
			if (*col >= width) *col = width - 1;
			s++;
		} else {
			s += printable(s, end, out, &w);
			if (*col + w > width) {
				(*row)++;
				*col = 0;
			}
			*col += w;
		}
	}
}

/* the last len bytes of the output */
static const char *tail(size_t len) {
	return ui.tail.data + ui.tail.len - len;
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

/* the output is everything above the panel, this moves the cursor too */
static void set_region(void) {
	printf("\033[1;%dr", ui.top);
}

/* Put the cursor where the output goes on, line is the part of the last line
 * that is on the screen. If that ends in the last column then the terminal
 * is about to wrap. It only knows that if the line is printed again. */
static void go_output(const char *line, size_t len) {
	int n = 0, col = 0;

	if (ui.out_col >= ui.width) {
		follow(line, len, ui.width, &n, &col);
		if (n <= ui.out_row) {
			go(ui.out_row - n, 0);
			fwrite(line, 1, len, stdout);
			return;
		}
	}
	go(ui.out_row, ui.out_col < ui.width?ui.out_col:ui.width - 1);
}

/* move the output up, to have more room below it */
static void scroll_output(int n) {
	go(ui.top - 1, 0);
	for (int i = 0; i < n; i++) putchar('\n');
	ui.out_row -= n;
}

/* change the size of the panel, the output moves up if it is in the way */
static void set_panel(int n) {
	int over = ui.top + n - ui.height;

	begin_output();
	if (over > 0) {
		scroll_output(over);
		ui.top -= over;
	}
	set_region();
	for (int i = n; i < ui.nrows && ui.top + i < ui.height; i++) {
		go(ui.top + i, 0);
		printf("\033[K");
	}
	go_output(tail(ui.line_shown), ui.line_shown);
	end_output();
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
			draw_row(ui.top + i, &rows[i]);
	free_rows(ui.rows, ui.nrows);
	ui.rows = rows;
	ui.nrows = n;
	ui.dirty = 0;
}

static void get_size(void) {
	struct winsize w;

	ui.height = 24;
	ui.width = 80;
	if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) && w.ws_row && w.ws_col) {
		ui.height = w.ws_row;
		ui.width = w.ws_col;
	}
	ui.real_height = ui.height;
	ui.real_width = ui.width;
	// less makes no sense, and would give a wrong scroll region
	if (ui.height < 5) ui.height = 5;
	if (ui.width < 10) ui.width = 10;
	rl_set_screen_size(ui.height, ui.width);
}

static void repair(void);

/* the terminal has certainly seen what we wrote before that */
static double settle_time(void) {
	return ui.tmux?TMUX_TIME:SETTLE_TIME;
}

static double quiet_time(void) {
	return ui.tmux?TMUX_TIME:QUIET_TIME;
}

/* the last len bytes of the output were printed just now */
static void printed(size_t len, int again) {
	double t = now();

	if (t - ui.recent_since >= settle_time()) {
		ui.recent[1] = t - ui.recent_since < 2*settle_time()?ui.recent[0]:0;
		ui.recent[0] = 0;
		ui.recent_since = t;
	}
	for (int i = 0; i < 2; i++) {
		if (!again) ui.recent[i] += len;
		else if (ui.recent[i] < len) ui.recent[i] = len;
	}
	ui.write_since = t;
}

static void begin_resize(void) {
	if (!ui.resizing) {
		ui.unsure = 0;
		ui.max_height = ui.height;
		ui.max_width = ui.width;
	}
	get_size();
	ui.resizing = 1;
	ui.resize_since = now();
	if (ui.resize_since - ui.write_since < settle_time()) {
		ui.unsure = 1;
		if (ui.height > ui.max_height) ui.max_height = ui.height;
		if (ui.width > ui.max_width) ui.max_width = ui.width;
	}
}

static int size_changed(void) {
	struct winsize w;

	return !ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) && w.ws_row && w.ws_col &&
		(w.ws_row != ui.real_height || w.ws_col != ui.real_width);
}

int ui_resizing(void) {
	return ui.resizing;
}

void ui_flush(void) {
	int moved;

	if (!ui.ready) return;
	if (size_changed()) {
		begin_resize();
	}
	if (ui.resizing) {
		// what is on the screen moves, wait until that is over
		if (now() - ui.resize_since < quiet_time()) return;
		repair();
		if (ui.resizing) return;
	}
	moved = ui.in_output;
	end_output();
	if (ui.dirty || moved) {
		if (ui.dirty) {
			printf("\033[?25l");
			draw_panel();
		}
		go(ui.top + ui.cur_row, ui.cur_col);
		printf("\033[?25h");
		ui.write_since = now();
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

static int paste_key(int count, int key) {
	char *s = ui.paste?(*ui.paste)(NULL):NULL;

	if (s) rl_insert_text(s);
	free(s);

	return 0;
}

/* readline gives ctrl-v the meaning that it has in the terminal, for each line */
static int bind_paste(void) {
	return rl_bind_key('V' & 0x1f, paste_key);
}

static int paste_text(int count, int key) {
	int start = rl_point, ret = rl_bracketed_paste_begin(count, key);
	char *text, *s;

	if (!ui.paste || rl_point <= start) return ret;
	text = rl_copy_text(start, rl_point);
	if ((s = (*ui.paste)(text))) {
		rl_delete_text(start, rl_point);
		rl_point = start;
		rl_insert_text(s);
	}
	free(text);
	free(s);

	return ret;
}

/* the terminal */

static void set_tty(const struct termios *t) {
	while (tcsetattr(STDIN_FILENO, TCSADRAIN, t) && errno == EINTR);
}

/* start to use the bottom of the screen, the cursor must be at the start of
 * the line where the output will go on */
static void open_panel(void) {
	printf("\0337\033[?2004h");
	free_rows(ui.rows, ui.nrows);
	ui.rows = NULL;
	ui.nrows = ui.in_output = 0;
	ui.cur_row = ui.cur_col = 0;
	ui.top = ui.out_row + 1;
	ui.dirty = 2;
	ui.ready = 1;
}

static void close_panel(void) {
	if (!ui.ready) return;
	if (ui.resizing) repair();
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

static int read_answer(int wait, int *height, int *width);

/* begin at the place of the cursor, what is above it is not ours */
static void start_output(void) {
	int row;

	// a terminal that does not know the first question skips it
	printf("\033[>c\033[6n");
	fflush(stdout);
	ui.answers++;
	row = read_answer(ANSWER_TIME, NULL, NULL);
	ui.out_row = (row < 1 || row > ui.height)?ui.height - 1:row - 1;
	ui.out_col = 0;
	buf_free(&ui.tail);
	ui.line_len = ui.line_shown = ui.held = 0;
	ui.recent[0] = ui.recent[1] = 0;
	ui.trimmed = ui.in_line = ui.resizing = 0;
	ui.newlines = 2;
	ui.old_width = ui.width;
	open_panel();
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
	rl_startup_hook = bind_paste;
	rl_bind_keyseq("\033[200~", paste_text);
	using_history();
	history_comment_char = '#';
	history_write_timestamps = 1;
	history_multiline_entries = 1;
	stifle_history(HISTORY_MAX);
	read_history(histfile);

	get_size();
	rl_callback_handler_install("", got_line);
	start_output();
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
	buf_free(&ui.tail);
	free(ui.insert);
	free(ui.status);
	free(ui.prompt);
	ui.insert = ui.status = ui.prompt = NULL;
	fclose(rl_outstream);
	rl_outstream = NULL;
}

void ui_set_paste(char *(*paste)(const char*)) {
	ui.paste = paste;
}

void ui_insert(const char *s) {
	free(ui.insert);
	ui.insert = estrdup(s);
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
 * are waiting for. Returns the row or -1, after at most wait ms. If there is
 * a second question, about the lower right corner, then it is the size */
static int read_answer(int wait, int *height, int *width) {
	char b[32];
	int len = 0, row = -1, last = -1, col, model;
	double end = now() + wait/1000.0;
	struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };

	while (ui.answers) {
		int left = (end - now())*1000;
		if (left < 0) left = 0;
		// the rest of a sequence is never far away
		if (poll(&p, 1, len && left < 50?50:left) <= 0 ||
				read(STDIN_FILENO, b + len, 1) != 1) break;
		len++;
		if (len > 2 && b[len-1] == 'R') {
			b[len] = '\0';
			row = last;
			if (sscanf(b, "\033[%d;%dR", &last, &col) != 2) last = -1;
			ui.answers--;
			len = 0;
		} else if (len > 3 && b[2] == '>' && b[len-1] == 'c') {
			b[len] = '\0';
			// xterm and screen
			if (sscanf(b, "\033[>%d", &model) == 1) {
				ui.no_reflow = model == 41 || model == 83;
				ui.tmux = model == 84;
			}
			len = 0;
		} else if (b[0] != '\033' || (len == 2 && b[1] != '[') ||
				(len > 2 && !strchr("0123456789;>", b[len-1])) || len == sizeof(b) - 1) {
			buf_add(&ui.keys, b, len);
			len = 0;
		}
	}
	if (len) buf_add(&ui.keys, b, len);
	if (!height || ui.answers) return height?-1:last;
	*height = last;
	*width = col;

	return row;
}

static void read_key(void) {
	rl_callback_read_char();
	// readline clears the line after on_line()
	if (!ui.insert) return;
	rl_insert_text(ui.insert);
	free(ui.insert);
	ui.insert = NULL;
	redisplay();
}

int ui_input_queued(void) {
	int some = ui.keys.pos < ui.keys.len;

	while (ui.keys.pos < ui.keys.len) read_key();

	return some;
}

void ui_input(void) {
	if (ui.answers) read_answer(0, NULL, NULL);
	else read_key();
	ui_input_queued();
}

void ui_resize(void) {
	// also if the size is what it was, it can have been different
	if (ui.ready) begin_resize();
}

/* The row where the last lines of the output start, now that the terminal
 * may have wrapped the lines in another way and moved them. The cursor moved
 * along with our panel. The last len bytes that
 * were shown start there. Returns -1 if the terminal does not answer, -2 if its size
 * is not what we think, and something smaller than 0 if it is above the screen */
static int find_line(size_t len) {
	int row, n = 0, col = 0, real_height, real_width;
	int width = ui.no_reflow?ui.old_width:ui.width;

	// this goes to the corner and back, it also ends the scroll region
	printf("\033[?25l\033[6n\0337\033[r\033[999;999H\033[6n\0338");
	fflush(stdout);
	ui.answers += 2;
	if ((row = read_answer(ANSWER_TIME, &real_height, &real_width)) < 0) return -1;
	if (real_height != ui.real_height || real_width != ui.real_width) {
		// the terminal knows more than the kernel
		if (ui.retries++ < 20) return -2;
	} else ui.retries = 0;
	row--;
	// from the cursor to the top of the panel
	if (!ui.no_reflow) row -= ui.cur_col/ui.width;
	for (int i = 0; i < ui.cur_row; i++)
		row -= 1 + (ui.no_reflow || !ui.rows[i].width?0:(ui.rows[i].width - 1)/ui.width);
	// and to the start of the lines above that
	row--;
	follow(tail(len + ui.held), len, width, &n, &col);

	return row - n < 0?-3:row - n;
}

/* The size of the terminal is stable again. Normally only the panel and the
 * line that is not complete yet are printed again. But if the terminal got
 * something from us while its size changed, there is no telling where that
 * went, then we print the whole screen again. A line that already scrolled
 * away can be there twice after that, but nothing is lost. */
static void repair(void) {
	size_t shown = ui.tail.len - ui.tail.pos - ui.held, len = ui.line_shown;
	size_t recent = now() - ui.recent_since < 2*settle_time() + quiet_time()?ui.recent[1]:ui.recent[0];
	int row, col = 0, rows = 0;

	// complete lines: what can have been damaged since the resize began, it may
	// have scrolled away already, and what was on the screen before that
	if (ui.unsure) while (len < shown) {
		const char *s = tail(ui.held + len), *start = tail(ui.held + shown);
		const char *line = s - 1;
		int c = 0;
		while (line > start && line[-1] != '\n') line--;
		if (len >= recent) follow(line, s - line, ui.max_width, &rows, &c);
		len += s - line;
		if (rows >= ui.max_height - ui.nrows && rows >= ui.height - ui.nrows) break;
	}

	row = find_line(len);
	if (row == -2 || size_changed()) {
		begin_resize();
		return;
	}
	if (row < 0 || row >= ui.height) {
		// the line starts above the screen
		if (!ui.unsure) {
			ui.unsure = 1;
			ui.max_height = ui.height;
			ui.max_width = ui.width;
			repair();
			return;
		}
		row = 0;
	} else if (ui.unsure && (ui.trimmed || len < shown)) row = 0;

	printf("\033[?25l\033[r");
	go(row, 0);
	// line by line: tmux saves the screen in its scrollback if we clear it,
	// and VTE saves lines that we delete
	for (int i = row; i < ui.height; i++) {
		go(i, 0);
		printf("\033[2K");
	}
	go(row, 0);
	len += ui.held;
	if (len) fwrite(tail(len), 1, len, stdout);
	follow(tail(len), len, ui.width, &row, &col);
	ui.out_row = row < ui.height?row:ui.height - 1;
	ui.out_col = col;
	ui.held = 0;
	ui.line_shown = ui.line_len;
	ui.resizing = ui.unsure = 0;
	ui.old_width = ui.width;
	open_panel();
	printed(len, 1);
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
	start_output();
	ui_flush();
}

/* output */

/* Print one line, or a part of it, without a newline; before is what we
 * already have of that line. If a line is wrapped at the bottom of the scroll
 * region, then some terminals (VTE) do not see it as one line anymore, for
 * copying and for a resize. So we make room first. */
static void print_part(const char *s, size_t len, size_t before) {
	int max = ui.top - 1, row = ui.out_row, col = ui.out_col, room;

	follow(s, len, ui.width, &row, &col);
	room = row - max;
	if (row > ui.out_row && room > 0 && room <= ui.out_row) {
		scroll_output(room);
		go_output(s - before, before);
	}
	fwrite(s, 1, len, stdout);
	follow(s, len, ui.width, &ui.out_row, &ui.out_col);
	if (ui.out_row > max) ui.out_row = max;
}

/* all output goes through here, it only has colours and what printable() and
 * ui_text() let through */
static void output(const char *s, size_t len) {
	const char *nl = memrchr(s, '\n', len);

	if (ui.ready && !ui.resizing && size_changed()) {
		begin_resize();
	}
	buf_add(&ui.tail, s, len);
	if (nl) ui.line_len = s + len - nl - 1;
	else ui.line_len += len;

	if (ui.ready && ui.resizing) ui.held += len;
	else {
		const char *part = tail(len), *end = part + len;
		size_t before = ui.line_shown;
		int row = ui.out_row, col = ui.out_col;

		begin_output();
		// as long as the screen is not full, the panel moves down
		follow(part, len, ui.width, &row, &col);
		if (row + 1 > ui.height - ui.nrows) row = ui.height - ui.nrows - 1;
		if (row + 1 > ui.top) {
			for (int i = 0; i < ui.nrows; i++) {
				go(ui.top + i, 0);
				printf("\033[K");
			}
			ui.top = row + 1;
			set_region();
			go_output(part - before, before);
			ui.dirty = 2;
		}
		while (part < end) {
			size_t n;
			nl = memchr(part, '\n', end - part);
			n = (nl?nl:end) - part;
			if (n) print_part(part, n, before);
			part += n;
			before = 0;
			if (!nl) break;
			putchar('\n');
			if (ui.out_row < ui.top - 1) ui.out_row++;
			ui.out_col = 0;
			part++;
		}
		ui.line_shown = ui.line_len;
		printed(len, 0);
	}

	if (ui.tail.len - ui.tail.pos > 2*TAIL_MIN + ui.held + ui.line_len) {
		nl = memchr(tail(TAIL_MIN + ui.held + ui.line_len), '\n', ui.tail.len);
		buf_consume(&ui.tail, nl + 1 - (ui.tail.data + ui.tail.pos));
		ui.trimmed = 1;
	}
}

void ui_newline(void) {
	if (!ui.in_line) return;
	output("\n", 1);
	ui.in_line = 0;
	ui.newlines = 1;
}

int ui_in_line(void) {
	return ui.in_line;
}

void ui_empty_line(void) {
	ui_newline();
	if (ui.newlines < 2) output("\n", 1);
	ui.newlines = 2;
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

char *ui_one_line(const char *s, int width) {
	const char *end = s + strlen(s);
	buf_t b = { 0 };
	int w, sum = 0;
	char out[16];

	setlocale(LC_CTYPE, "");
	buf_add(&b, "", 0);
	while (s < end) {
		if (strchr(" \t\r\n", *s)) {
			s += strspn(s, " \t\r\n");
			strcpy(out, " ");
			w = 1;
		} else s += printable(s, end, out, &w);
		if ((sum += w) > width) break;
		buf_add(&b, out, strlen(out));
	}

	return b.data;
}

int ui_width(void) {
	return ui.width;
}

void ui_text(style_t style, const char *s, size_t len) {
	const char *end = s + len;
	buf_t b = { 0 }, sgr = { 0 };
	int styled = 0, w;
	char out[16];

	if (!len) return;
	for (size_t i = 0; i < sizeof(codes)/sizeof(codes[0]) && ui.color; i++)
		if (style & (1u<<i)) buf_printf(&sgr, "\033[%sm", codes[i]);
	while (s < end) {
		if (*s == '\r' && s + 1 < end && s[1] == '\n') s++;
		if (*s == '\n') {
			// every line has its own colours, we may have to print it again
			if (styled) buf_add(&b, "\033[0m", 4);
			styled = 0;
			buf_add(&b, s++, 1);
			ui.newlines++;
			ui.in_line = 0;
			continue;
		}
		if (sgr.len && !styled) buf_add(&b, sgr.data, sgr.len);
		styled = sgr.len != 0;
		ui.newlines = 0;
		ui.in_line = 1;
		if (*s == '\t') buf_add(&b, s++, 1);
		else {
			s += printable(s, end, out, &w);
			buf_add(&b, out, strlen(out));
		}
	}
	if (styled) buf_add(&b, "\033[0m", 4);
	output(b.data, b.len);
	buf_free(&b);
	buf_free(&sgr);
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
