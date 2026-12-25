/* md.c - shows markdown while it arrives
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
#include <ctype.h>
#include "verbose.h"
#include "buf.h"
#include "md.h"
#include "ui.h"

#define MAX_HOLD	2000	// bytes, a '*' without partner for so long is just a '*'
#define MAX_COLUMNS	32
#define MORE		((size_t)-1)

int md_raw = 0;

typedef struct cell_s {
	const char *s;
	size_t len;
	int width;
} cell_t;

static struct {
	buf_t in;		// not printed yet
	int in_line;		// the start of this line is done
	style_t style;		// of this line
	char last;		// printed character, to see if a '*' is inside a word
	char fence;		// '`' or '~' if we are in a block of code
	size_t fence_len, fence_indent;
	int diff;		// the code is a diff
	buf_t table;		// lines
	int measuring, width;	// do not print, only add up the width
} md;

static void emit(style_t style, const char *s, size_t len) {
	if (!len) return;
	md.last = s[len-1];
	if (md.measuring) md.width += ui_text_width(s, len);
	else ui_text(style, s, len);
}

static size_t run(const char *s, const char *end, char c) {
	size_t n = 0;

	while (s + n < end && s[n] == c) n++;

	return n;
}

static size_t spaces(const char *s, const char *end) {
	size_t n = 0;

	while (s + n < end && (s[n] == ' ' || s[n] == '\t')) n++;

	return n;
}

/* the end of a line of code (or the start of the closing backticks), or
 * NULL; s is just after the n opening backticks */
static const char *close_code(const char *s, const char *end, size_t n) {
	while (s < end) {
		size_t m = run(s, end, '`');
		if (m == n) return s;
		s += m?m:1;
	}

	return NULL;
}

/* find the partner of n times c, s is just after the opening */
static const char *close_emphasis(const char *s, const char *end, char c, size_t n) {
	const char *start = s, *code;

	while (s < end) {
		size_t m = run(s, end, c);
		if (*s == '\\') s += 2;
		else if (*s == '`') {
			m = run(s, end, '`');
			code = close_code(s + m, end, m);
			s = code?code + m:s + m;
		} else if (!m) s++;
		else {
			// a '*' or '_' in a word does not end anything
			if (m == n && s > start && !isspace((unsigned char)s[-1]) &&
					(n > 1 || s + m == end || !isalnum((unsigned char)s[m]))) return s;
			s += m;
		}
	}

	return NULL;
}

static void print_inline(style_t style, const char *s, const char *end);

/* something special at s, returns its length if it is printed, 0 if it is
 * nothing special after all, or MORE */
static size_t special(style_t style, const char *s, const char *end, int complete) {
	const char *e, *url;
	size_t n = run(s, end, *s), more = (complete || end - s > MAX_HOLD)?0:MORE;

	switch (*s) {
		case '\\':
			if (s + 1 == end) return more;
			// \( and \[ start a formula
			if (!ispunct((unsigned char)s[1]) || strchr("()[]", s[1])) return 0;
			emit(style, s + 1, 1);
			return 2;
		case '`':
			if (s + n == end) return more;
			if (!(e = close_code(s + n, end, n))) return more;
			// it could be the start of a longer run
			if (e + n == end && more) return more;
			s += n;
			if (e - s > 2 && *s == ' ' && e[-1] == ' ') emit(style|CYAN, s + 1, e - s - 2);
			else emit(style|CYAN, s, e - s);
			return e - s + 2*n;
		case '*':
		case '_':
		case '~':
			if (s + n == end) return more;
			if (isspace((unsigned char)s[n]) || n > 3 || (*s == '~' && n != 2) ||
					(*s == '_' && n != 1)) return 0;	// __init__ is no emphasis
			if (n == 1 && isalnum((unsigned char)md.last)) return 0;
			if (!(e = close_emphasis(s + n, end, *s, n))) return more;
			if (e + n == end && more) return more;
			if (*s == '~') style |= STRIKE;
			else style |= (n&1?ITALIC:0)|(n&2?BOLD:0);
			print_inline(style, s + n, e);
			return e - s + n;
		case '!':
			if (s + 1 == end) return more;
			if (s[1] != '[') return 0;
			n = special(style, s + 1, end, complete);
			return (n && n != MORE)?n + 1:n;
		case '[':
			if (!(e = memchr(s, ']', end - s)) || e + 1 == end) return more;
			if (e[1] != '(' || e == s + 1) return 0;
			url = e + 2;
			if (!(end = memchr(url, ')', end - url))) return more;
			print_inline(style|UNDERLINE, s + 1, e);
			if (end - url != e - s - 1 || memcmp(url, s + 1, end - url)) {
				emit(DIM, " (", 2);
				emit(DIM, url, end - url);
				emit(DIM, ")", 1);
			}
			return end + 1 - s;
		case '<':
			if (end - s < 5) return more;
			if (strncmp(s, "<http", 5)) return 0;
			if (!(e = memchr(s, '>', end - s))) return more;
			emit(style|UNDERLINE, s + 1, e - s - 1);
			return e + 1 - s;
	}

	return 0;
}

/* returns how much of the text is printed, all of it if it is complete */
static size_t print_some(style_t style, const char *start, const char *end, int complete) {
	const char *s = start;

	while (s < end) {
		const char *t = s;
		size_t n;
		while (t < end && !strchr("\\`*_~![<", *t)) t++;
		emit(style, s, t - s);
		s = t;
		if (s == end) break;
		if ((n = special(style, s, end, complete)) == MORE) break;
		if (!n) {
			n = run(s, end, *s);
			emit(style, s, n);
		}
		s += n;
	}

	return s - start;
}

static void print_inline(style_t style, const char *s, const char *end) {
	print_some(style, s, end, 1);
}

/* tables */

static int split_row(const char *s, const char *end, cell_t *cells) {
	int n = 0;

	while (end > s && isspace((unsigned char)end[-1])) end--;
	s += spaces(s, end);
	if (s < end && *s == '|') s++;
	while (s < end && n < MAX_COLUMNS) {
		const char *e = s, *code;
		while (e < end && *e != '|') {
			if (*e == '\\' && e + 1 < end) e += 2;
			else if (*e == '`' && (code = close_code(e + run(e, end, '`'), end,
							run(e, end, '`')))) e = code + run(code, end, '`');
			else e++;
		}
		cells[n].s = s + spaces(s, e);
		cells[n].len = e - cells[n].s;
		while (cells[n].len && isspace((unsigned char)cells[n].s[cells[n].len-1])) cells[n].len--;
		md.measuring = 1;
		md.width = 0;
		md.last = '\0';
		print_inline(PLAIN, cells[n].s, cells[n].s + cells[n].len);
		md.measuring = 0;
		cells[n++].width = md.width;
		s = e + 1;
	}

	return n;
}

static void print_cell(style_t style, const cell_t *c) {
	md.last = '\0';
	print_inline(style, c->s, c->s + c->len);
}

static void print_table(void) {
	const char *s, *nl, *end;
	cell_t cells[MAX_COLUMNS], head[MAX_COLUMNS];
	int width[MAX_COLUMNS] = { 0 }, right[MAX_COLUMNS] = { 0 };
	int nhead = 0, total = 0, row = 0, table = 0;
	buf_t t = md.table;

	if (!t.len) return;
	memset(&md.table, 0, sizeof(md.table));
	end = t.data + t.len;

	for (s = t.data; s < end; s = nl + 1, row++) {
		int n;
		nl = memchr(s, '\n', end - s);
		if (row == 1) {
			n = split_row(s, nl, cells);
			table = n == nhead && strspn(s, "|:- \t\r") == (size_t)(nl - s);
			for (int i = 0; i < n; i++)
				right[i] = cells[i].len && cells[i].s[cells[i].len-1] == ':' &&
					cells[i].s[0] != ':';
			continue;
		}
		n = split_row(s, nl, cells);
		if (!row) {
			nhead = n;
			memcpy(head, cells, sizeof(head));
		}
		for (int i = 0; i < n; i++) if (cells[i].width > width[i]) width[i] = cells[i].width;
	}
	for (int i = 0; i < nhead; i++) total += width[i] + 3;

	for (s = t.data, row = 0; s < end; s = nl + 1, row++) {
		int n;
		nl = memchr(s, '\n', end - s);
		if (!table) {
			print_inline(PLAIN, s, nl + 1);
			continue;
		}
		n = split_row(s, nl, cells);
		if (n > nhead) n = nhead;
		if (total - 3 >= ui_width()) {
			// too wide, every cell gets its own line
			if (row < 2) continue;
			for (int i = 0; i < n; i++) {
				print_cell(BOLD, &head[i]);
				ui_text(DIM, ": ", 2);
				print_cell(PLAIN, &cells[i]);
				ui_text(PLAIN, "\n", 1);
			}
			if (nl + 1 < end) ui_text(PLAIN, "\n", 1);
			continue;
		}
		for (int i = 0; i < nhead; i++) {
			int pad = width[i] - (i < n?cells[i].width:0);
			if (row == 1) {
				for (int j = 0; j < width[i]; j++) ui_printf(DIM, "─");
				if (i < nhead - 1) ui_printf(DIM, "─┼─");
				continue;
			}
			if (right[i]) ui_printf(PLAIN, "%*s", pad, "");
			if (i < n) print_cell(row?PLAIN:BOLD, &cells[i]);
			// no spaces at the end of a line, nobody wants to copy them
			if (!right[i] && i < nhead - 1) ui_printf(PLAIN, "%*s", pad, "");
			if (i < nhead - 1) ui_printf(DIM, " │ ");
		}
		ui_text(PLAIN, "\n", 1);
	}
	md.last = '\0';
	buf_free(&t);
}

/* lines */

/* a line of a block of code, or the end of the block */
static void code_line(const char *s, size_t len) {
	const char *end = s + len;
	size_t i = spaces(s, end), n = run(s + i, end, md.fence);
	style_t style = md.diff?PLAIN:CYAN;

	if (n >= md.fence_len && s[i + n + strspn(s + i + n, " \t\r\n")] == '\0') {
		md.fence = '\0';
		return;
	}
	if (i > md.fence_indent) i = md.fence_indent;
	s += i;
	if (md.diff && *s == '+') style = GREEN;
	else if (md.diff && *s == '-') style = RED;
	else if (md.diff && *s == '@') style = CYAN;
	ui_text(style, s, end - s);
}

/* The start of a line decides what it is. Returns the length of what is
 * done, 0 if this is normal text, or MORE. nl is the newline, or NULL if we
 * do not have it yet */
static size_t line_start(const char *start, const char *end, const char *nl) {
	const char *s = start + spaces(start, end), *rest;
	size_t n;

	if (s == end) return MORE;
	n = run(s, end, *s);
	if (*s != '|') print_table();

	switch (*s) {
		case '|':
			if (!nl) return MORE;
			buf_add(&md.table, start, nl + 1 - start);
			return nl + 1 - start;
		case '#':
			if (s + n == end) return MORE;
			if (n > 6 || s[n] != ' ') return 0;
			md.style = n == 1?BOLD|UNDERLINE|CYAN:n == 2?BOLD|CYAN:BOLD;
			md.in_line = 1;
			return s + n + 1 - start;
		case '`':
		case '~':
			if (s + n == end) return MORE;
			if (n < 3) return 0;
			if (!nl) return MORE;
			// ``` on one line with its end is no block
			if (*s == '`' && memchr(s + n, '`', nl - s - n)) return 0;
			md.fence = *s;
			md.fence_len = n;
			md.fence_indent = s - start;
			rest = s + n + spaces(s + n, nl);
			md.diff = !strncmp(rest, "diff", 4) || !strncmp(rest, "patch", 5);
			return nl + 1 - start;
		case '>':
			if (s + 1 == end) return MORE;
			ui_printf(DIM, "│ ");
			md.style |= ITALIC;
			// there can be a list or another quote in it
			return s + 1 + (s[1] == ' ') - start;
		case '-':
		case '*':
		case '_':
		case '+':
			rest = s;
			while (rest < end && (*rest == *s || *rest == ' ' || *rest == '\r')) rest++;
			if (rest == end) return MORE;
			if (*rest == '\n' && *s != '+') {
				int m = 0;
				for (rest = s; rest < nl; rest++) m += *rest == *s;
				if (m >= 3) {
					for (m = 0; m < 40 && m < ui_width() - 1; m++) ui_printf(DIM, "─");
					ui_text(PLAIN, "\n", 1);
					md.style = PLAIN;
					return nl + 1 - start;
				}
			}
			if (*s == '_' || s[1] != ' ') return 0;
			if (end - s < 6 && !nl) return MORE;
			ui_text(PLAIN, start, s - start);
			md.in_line = 1;
			if (!strncmp(s + 2, "[ ] ", 4)) ui_printf(CYAN, "☐ ");
			else if (!strncasecmp(s + 2, "[x] ", 4)) ui_printf(CYAN, "☑ ");
			else {
				ui_printf(CYAN, "• ");
				return s + 2 - start;
			}
			return s + 6 - start;
	}
	if (isdigit((unsigned char)*s)) {
		for (rest = s; rest < end && isdigit((unsigned char)*rest); rest++);
		if (rest == end || rest + 1 == end) return rest - s > 9?0:MORE;
		if ((*rest != '.' && *rest != ')') || rest[1] != ' ') return 0;
		ui_text(PLAIN, start, s - start);
		ui_text(CYAN, s, rest + 1 - s);
		md.in_line = 1;
		return rest + 1 - start;
	}

	return 0;
}

static void work(int complete) {
	while (md.in.pos < md.in.len) {
		const char *s = md.in.data + md.in.pos, *end = md.in.data + md.in.len;
		const char *nl = memchr(s, '\n', end - s);
		size_t n;

		if (md.fence) {
			if (!nl) return;
			buf_t line = { 0 };
			buf_add(&line, s, nl + 1 - s);
			buf_consume(&md.in, line.len);
			code_line(line.data, line.len);
			buf_free(&line);
			continue;
		}
		if (!md.in_line) {
			if (*s == '\n') print_table();
			else {
				if ((n = line_start(s, nl?nl + 1:end, nl)) == MORE) return;
				if (n) {
					buf_consume(&md.in, n);
					continue;
				}
			}
			md.in_line = 1;
			md.last = '\0';
		}
		if (nl) {
			print_inline(md.style, s, nl - (nl > s && nl[-1] == '\r'));
			ui_text(PLAIN, "\n", 1);
			buf_consume(&md.in, nl + 1 - s);
			md.in_line = 0;
			md.style = PLAIN;
			md.last = '\0';
		} else {
			n = print_some(md.style, s, end, complete);
			if (n) buf_consume(&md.in, n);
			return;
		}
	}
}

void md_text(const char *s, size_t len) {
	if (md_raw) {
		ui_text(PLAIN, s, len);
		return;
	}
	buf_add(&md.in, s, len);
	work(0);
}

void md_end(void) {
	// a line that is not complete is easy to complete
	if (md.in.pos < md.in.len || md.in_line) {
		buf_add(&md.in, "\n", 1);
		work(1);
	}
	print_table();
	buf_free(&md.in);
	memset(&md, 0, sizeof(md));
}
