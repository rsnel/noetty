/* args.c - shows the arguments of a tool while the model writes them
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
#include <string.h>
#include "verbose.h"
#include "buf.h"
#include "args.h"

#define MAX_DEPTH	32
#define MAX_FIRST	200	// bytes, longer first lines are not kept back

static struct {
	char stack[MAX_DEPTH];	// '{' or '['
	int depth, done, bad;
	int key;		// the next string is a key
	int fresh;		// there is only an indent and "- " on this line
	int string;		// we are in a string
	int escape;		// 1: after a backslash, 2-5: digits of \u
	unsigned int code, high;	// of \u, the first half of a pair
	int first;		// the first line of the value, it is still in text
	int scalar;		// in a number, true, false or null
	buf_t text;		// decoded, not printed yet
	style_t style;
} a;

style_t args_style(const char *key) {
	return !strcmp(key, "old_string")?RED:!strcmp(key, "new_string")?GREEN:PLAIN;
}

void args_indented(style_t style, const char *indent, const char *s, size_t len) {
	const char *end = s + len;

	while (s < end) {
		const char *nl = memchr(s, '\n', end - s), *next = nl?nl + 1:end;
		if (!ui_in_line() && next - s > (nl != NULL)) ui_text(DIM, indent, strlen(indent));
		ui_text(style, s, next - s);
		s = next;
	}
}

static const char *indent(int depth) {
	static char s[2*MAX_DEPTH + 3];

	memset(s, ' ', 2*depth);
	s[2*depth] = '\0';

	return s;
}

void args_start(void) {
	buf_t text = a.text;

	text.pos = text.len = 0;
	memset(&a, 0, sizeof(a));
	a.text = text;
}

static void clear_text(void) {
	a.text.pos = a.text.len = 0;
}

static void add_code(unsigned int c) {
	char s[4];
	int n = 0;

	if (c < 0x80) s[n++] = c;
	else if (c < 0x800) {
		s[n++] = 0xc0|(c>>6);
		s[n++] = 0x80|(c&0x3f);
	} else if (c < 0x10000) {
		s[n++] = 0xe0|(c>>12);
		s[n++] = 0x80|((c>>6)&0x3f);
		s[n++] = 0x80|(c&0x3f);
	} else {
		s[n++] = 0xf0|(c>>18);
		s[n++] = 0x80|((c>>12)&0x3f);
		s[n++] = 0x80|((c>>6)&0x3f);
		s[n++] = 0x80|(c&0x3f);
	}
	buf_add(&a.text, s, n);
}

/* print what we have of a value */
static void flush_text(int end) {
	const char *s = a.text.data;
	size_t len = a.text.len;

	if (a.key || !len) return;
	if (a.first) {
		// a text with more than one line starts below its key
		if (memchr(s, '\n', len)) ui_newline();
		else if (!end && len < MAX_FIRST) return;
		a.first = 0;
	}
	args_indented(a.style, indent(a.depth + 1), s, len);
	clear_text();
}

/* a value starts */
static void begin_value(void) {
	if (a.stack[a.depth-1] != '[') return;
	ui_newline();
	ui_printf(DIM, "%s- ", indent(a.depth));
	a.fresh = 1;
}

static void end_string(void) {
	a.string = 0;
	if (!a.key) {
		flush_text(1);
		return;
	}
	a.key = 0;
	if (!a.fresh) {
		ui_newline();
		ui_text(DIM, indent(a.depth), 2*a.depth);
	}
	a.fresh = 0;
	buf_add(&a.text, "", 1);
	ui_printf(DIM, "%s: ", a.text.data);
	a.style = args_style(a.text.data);
	clear_text();
}

static void in_string(char c) {
	static const char from[] = "nrtbf", to[] = "\n\r\t\b\f";
	const char *s;

	if (a.escape > 1) {
		int digit = c >= '0' && c <= '9'?c - '0':(c|32) >= 'a' && (c|32) <= 'f'?(c|32) - 'a' + 10:-1;
		if (digit < 0) a.bad = 1;
		a.code = 16*a.code + digit;
		if (++a.escape < 6) return;
		a.escape = 0;
		if (a.code >= 0xd800 && a.code < 0xdc00) a.high = a.code;
		else if (a.high && a.code >= 0xdc00 && a.code < 0xe000) {
			add_code(0x10000 + ((a.high - 0xd800)<<10) + a.code - 0xdc00);
			a.high = 0;
		} else add_code(a.code);
	} else if (a.escape) {
		a.escape = 0;
		if (c == 'u') {
			a.escape = 2;
			a.code = 0;
		} else if ((s = strchr(from, c)) && *s) buf_add(&a.text, to + (s - from), 1);
		else buf_add(&a.text, &c, 1);
	} else if (c == '\\') a.escape = 1;
	else if (c == '"') end_string();
	else buf_add(&a.text, &c, 1);
}

static void add_char(char c) {
	if (a.string) {
		in_string(c);
		return;
	}
	if (a.scalar && strchr(",]} \t\r\n", c)) {
		a.scalar = 0;
		flush_text(1);
	}
	switch (c) {
		case ' ': case '\t': case '\r': case '\n': case ':':
			break;
		case '"':
			if (!a.depth) a.bad = 1;
			else {
				if (!a.key) begin_value();
				a.string = a.first = 1;
			}
			break;
		case '{': case '[':
			if (a.depth) begin_value();
			else if (c != '{') a.bad = 1;
			if (a.depth == MAX_DEPTH) a.bad = 1;
			else a.stack[a.depth++] = c;
			a.key = c == '{';
			break;
		case '}': case ']':
			if (!a.depth || a.stack[a.depth-1] != (c == '}'?'{':'[')) a.bad = 1;
			else if (!--a.depth) a.done = 1;
			a.key = a.fresh = 0;
			break;
		case ',':
			a.key = a.depth && a.stack[a.depth-1] == '{';
			a.fresh = 0;
			break;
		default:
			if (!a.depth || a.key) {
				a.bad = 1;
				break;
			}
			if (!a.scalar) {
				begin_value();
				a.scalar = a.first = 1;
				a.style = PLAIN;
			}
			buf_add(&a.text, &c, 1);
	}
}

void args_text(const char *s, size_t len) {
	for (size_t i = 0; i < len && !a.bad && !a.done; i++) add_char(s[i]);
	if (a.string && !a.bad) flush_text(0);
}

int args_end(void) {
	// a key that is not complete is of no use
	if (!a.key) flush_text(1);
	clear_text();
	ui_newline();

	return a.done && !a.bad;
}
