/* ui.c - scrolling terminal output with a readline prompt below it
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
#include <stdarg.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <readline/readline.h>
#include <readline/history.h>
#include "verbose.h"
#include "buf.h"
#include "ui.h"

#define HISTORY_MAX	1000

static struct {
	struct termios saved, quiet;
	void (*on_line)(char*);
	const char *histfile;
	int shown, in_line, history, color;
	char status[128];	// empty if there is none
	char *typed;	// what was in the prompt when it was hidden
	int point;
	char **words;
	size_t nwords;
} ui;

static const char *codes[] = { "", "\033[2m", "\033[1m", "\033[31m", "\033[32m", "\033[36m" };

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

static int insert_newline(int count, int key) {
	return rl_insert(count, '\n');
}

static void set_tty(const struct termios *t) {
	while (tcsetattr(STDIN_FILENO, TCSADRAIN, t) && errno == EINTR);
}

/* readline does not show what is typed if echo was off when it started, and
 * we did that ourselves */
static void prep_terminal(int meta) {
	rl_prep_terminal(meta);
	rl_tty_set_echoing(1);
}

static void restore_tty(void) {
	set_tty(&ui.saved);
	// bracketed paste off, normal colours
	if (write(STDOUT_FILENO, "\033[?2004l\033[0m", 12) < 0) return;
}

void ui_init(void (*on_line)(char*), const char *histfile) {
	if (tcgetattr(STDIN_FILENO, &ui.saved)) FATAL_errno("tcgetattr()");
	ui.on_line = on_line;
	ui.histfile = histfile;
	ui.color = !getenv("NO_COLOR") || !*getenv("NO_COLOR");

	// while there is no prompt nothing is echoed, what is typed waits in
	// the terminal until readline reads it
	ui.quiet = ui.saved;
	ui.quiet.c_lflag &= ~(ECHO|ICANON);
	ui.quiet.c_cc[VMIN] = 1;
	ui.quiet.c_cc[VTIME] = 0;
	set_tty(&ui.quiet);
	atexit(restore_tty);
	printf("\033[?2004h");

	rl_readline_name = "noetty";
	rl_catch_signals = 0;
	rl_prep_term_function = prep_terminal;
	rl_catch_sigwinch = 0;
	rl_attempted_completion_function = complete;
	rl_variable_bind("enable-bracketed-paste", "on");
	rl_bind_keyseq("\033\r", insert_newline);	// alt-enter
	using_history();
	history_comment_char = '#';
	history_write_timestamps = 1;
	history_multiline_entries = 1;
	stifle_history(HISTORY_MAX);
	read_history(histfile);
}

void ui_free(void) {
	ui_hide();
	ui_status(NULL);
	ui_newline();
	write_history(ui.histfile);
	free(ui.typed);
	ui_set_commands(NULL, 0);
	clear_history();
}

void ui_set_commands(char **words, size_t n) {
	for (size_t i = 0; i < ui.nwords; i++) free(ui.words[i]);
	free(ui.words);
	ui.words = words;
	ui.nwords = n;
}

static void got_line(char *line) {
	ui.shown = 0;
	rl_callback_handler_remove();
	printf("\033[?2004h");
	fflush(stdout);
	if (!line) printf("\n");
	else if (ui.history && *line) {
		HIST_ENTRY *last = history_length?history_get(history_base + history_length - 1):NULL;
		if (!last || strcmp(last->line, line)) add_history(line);
	}
	(*ui.on_line)(line);
}

void ui_prompt(const char *prompt, int keep, int history) {
	if (ui.shown) return;
	ui_status(NULL);
	ui_newline();
	fflush(stdout);
	ui.history = history;
	rl_callback_handler_install(prompt, got_line);
	if (keep && ui.typed) {
		rl_insert_text(ui.typed);
		rl_point = ui.point;
		rl_redisplay();
	}
	free(ui.typed);
	ui.typed = NULL;
	ui.shown = 1;
}

void ui_hide(void) {
	if (!ui.shown) return;
	free(ui.typed);
	ui.typed = estrdup(rl_line_buffer);
	ui.point = rl_point;
	rl_clear_visible_line();
	fflush(rl_outstream);
	rl_replace_line("", 0);
	rl_callback_handler_remove();
	printf("\r\033[K\033[?2004h");
	ui.shown = 0;
}

int ui_prompt_shown(void) {
	return ui.shown;
}

void ui_input(void) {
	rl_callback_read_char();
}

void ui_drain(void) {
	tcflush(STDIN_FILENO, TCIFLUSH);
}

void ui_clear_line(void) {
	if (!ui.shown) return;
	rl_point = rl_end;
	rl_redisplay();
	printf("^C\n");
	fflush(stdout);
	rl_free_line_state();
	rl_callback_sigcleanup();
	rl_replace_line("", 0);
	rl_on_new_line();
	rl_redisplay();
}

void ui_resize(void) {
	if (ui.shown) rl_resize_terminal();
}

void ui_continued(void) {
	set_tty(&ui.quiet);
	printf("\033[?2004h");
	if (ui.shown) {
		prep_terminal(1);
		rl_on_new_line();
		rl_redisplay();
	}
	fflush(stdout);
}

static void begin_output(void) {
	ui_hide();
	if (*ui.status) {
		printf("\r\033[K");
		*ui.status = '\0';
	}
}

void ui_newline(void) {
	if (!ui.in_line) return;
	putchar('\n');
	ui.in_line = 0;
}

static int cont(const unsigned char *s, const unsigned char *end, int n) {
	if (end - s <= n) return 0;
	for (int i = 1; i <= n; i++) if ((s[i]&0xc0) != 0x80) return 0;
	return 1;
}

/* The model and the output of its tools can contain anything. An escape
 * sequence could write to the clipboard or hide a part of a command that
 * needs approval, so could the characters that change the direction of the
 * text. */
void ui_text(style_t style, const char *text, size_t len) {
	const unsigned char *s = (const unsigned char*)text, *end = s + len;

	if (!len) return;
	begin_output();
	if (ui.color && style) fputs(codes[style], stdout);
	for (; s < end; s++) {
		if (*s == '\n' || *s == '\t') putchar(*s);
		else if (*s == '\r' && s + 1 < end && s[1] == '\n') continue;
		else if (*s < 0x20) printf("^%c", *s + 0x40);
		else if (*s == 0x7f) printf("^?");
		else if (*s < 0x80) putchar(*s);
		else {
			int n = (*s >= 0xf0)?3:(*s >= 0xe0)?2:1;
			unsigned int cp;
			if (*s < 0xc2 || *s > 0xf4 || !cont(s, end, n)) {
				putchar('?');
				continue;
			}
			cp = *s & (0x3f>>n);
			for (int i = 1; i <= n; i++) cp = (cp<<6)|(s[i]&0x3f);
			if (cp < 0xa0 || cp == 0x061c || cp == 0x200b || cp == 0x200e || cp == 0x200f ||
					(cp >= 0x2028 && cp <= 0x202e) ||
					(cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff ||
					(cp >= 0xe0000 && cp <= 0xe007f)) printf("<U+%04X>", cp);
			else fwrite(s, 1, n + 1, stdout);
			s += n;
		}
	}
	if (ui.color && style) fputs("\033[0m", stdout);
	ui.in_line = text[len-1] != '\n';
	fflush(stdout);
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
	if (ui.shown || ui.in_line) return;
	if (!s) s = "";
	if (!strcmp(s, ui.status)) return;
	if (*ui.status) printf("\r\033[K");
	snprintf(ui.status, sizeof(ui.status), "%s", s);
	if (*s) printf("%s%s%s", ui.color?codes[DIM]:"", s, ui.color?"\033[0m":"");
	fflush(stdout);
}
