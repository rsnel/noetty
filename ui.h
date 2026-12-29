/* ui.h - scrolling output above a fixed status line and prompt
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
#ifndef NOETTY_UI_H
#define NOETTY_UI_H 1

#include <stddef.h>

/* can be combined */
enum { PLAIN = 0, DIM = 1, BOLD = 2, ITALIC = 4, UNDERLINE = 8, STRIKE = 16,
	RED = 32, GREEN = 64, YELLOW = 128, CYAN = 256 };
typedef unsigned int style_t;

/* The output scrolls in the normal screen of the terminal, only the last few
 * lines are kept out of that (with a scroll region), for the status line and
 * the prompt; until the screen is full they are just below the output. The mouse is left alone. So selecting text, pasting with the
 * middle button and the scrollback work as in the shell. ncurses would take
 * the whole screen, without scrollback.
 *
 * Everything is only visible after ui_flush() */

/* on_line gets each line (to be freed by on_line) or NULL on EOF */
void ui_init(void (*on_line)(char*), const char *histfile);

void ui_free(void);

/* Called for ctrl-v with NULL, and for a pasted text. Returns what to put in the
 * prompt instead (to be freed by ui), or NULL */
void ui_set_paste(char *(*paste)(const char*));

/* start the next line with this, for on_line */
void ui_insert(const char*);

/* print untrusted text: control characters are made visible */
void ui_text(style_t, const char*, size_t);

void ui_printf(style_t, const char*, ...) __attribute__((format(printf, 2, 3)));

/* the number of columns that ui_text() uses for one line of text */
int ui_text_width(const char*, size_t);

/* text without control characters or newlines, at most width columns, to be
 * freed by the caller; works without ui_init() */
char *ui_one_line(const char *text, int width);

/* the width of the screen */
int ui_width(void);

/* start at the beginning of a line */
void ui_newline(void);

/* something is printed on the current line */
int ui_in_line(void);

/* the same, and have an empty line above it */
void ui_empty_line(void);

void ui_status(const char*);

/* lines above the status line, for example prompts that wait */
void ui_set_waiting(char **lines, size_t n);

/* history: remember what is typed */
void ui_set_prompt(const char *prompt, int history);

void ui_flush(void);

/* stdin is readable */
void ui_input(void);

/* handle keys that came with an answer of the terminal, returns if there were */
int ui_input_queued(void);

/* the number of bytes that is typed on the current line */
int ui_typed(void);

/* throw away the current line */
void ui_clear_line(void);

/* The size of the terminal changes. Nothing is printed until that is over,
 * call ui_flush() often as long as ui_resizing() */
void ui_resize(void);

int ui_resizing(void);

/* ctrl-z, returns when we may continue */
void ui_suspend(void);

/* words for completion after a '/', to be freed by ui */
void ui_set_commands(char **words, size_t n);

#endif /* NOETTY_UI_H */
