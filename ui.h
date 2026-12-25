/* ui.h - scrolling terminal output with a readline prompt below it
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

typedef enum style_e { PLAIN, DIM, BOLD, RED, GREEN, CYAN } style_t;

/* The output simply scrolls, in the normal screen of the terminal, and the
 * mouse is left alone. So selecting text, pasting with the middle button
 * and the scrollback work as in the shell. */

/* on_line gets each line (to be freed by on_line) or NULL on EOF */
void ui_init(void (*on_line)(char*), const char *histfile);

void ui_free(void);

/* print untrusted text: control characters are made visible */
void ui_text(style_t, const char*, size_t);

void ui_printf(style_t, const char*, ...) __attribute__((format(printf, 2, 3)));

/* start at the beginning of a line */
void ui_newline(void);

/* a line at the bottom that disappears at the next output, NULL removes it */
void ui_status(const char*);

/* show the prompt, keeps what was typed before if keep is set */
void ui_prompt(const char *prompt, int keep, int history);

/* hide the prompt and remember what was typed */
void ui_hide(void);

int ui_prompt_shown(void);

/* stdin is readable, and the prompt is shown */
void ui_input(void);

/* throw away what was typed, but not read yet */
void ui_drain(void);

/* throw away the current line (ctrl-c) */
void ui_clear_line(void);

void ui_resize(void);

void ui_continued(void);

/* words for completion after a '/', to be freed by ui */
void ui_set_commands(char **words, size_t n);

#endif /* NOETTY_UI_H */
