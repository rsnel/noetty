/* buf.h - a growing buffer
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
#ifndef NOETTY_BUF_H
#define NOETTY_BUF_H 1

#include <stddef.h>

typedef struct buf_s {
	char *data;	// always null terminated, if not NULL
	size_t pos;	// everything before pos is consumed
	size_t len, size;
} buf_t;

void *ecalloc(size_t, size_t);

char *estrdup(const char*);

char *easprintf(const char*, ...) __attribute__((format(printf, 1, 2)));

void buf_add(buf_t*, const void*, size_t);

void buf_printf(buf_t*, const char*, ...) __attribute__((format(printf, 2, 3)));

void buf_consume(buf_t*, size_t);

void buf_free(buf_t*);

/* read once from fd, returns what read() returns */
ssize_t buf_read(buf_t*, int);

/* write as much as fd takes, returns -1 on error */
int buf_write(buf_t*, int);

#endif /* NOETTY_BUF_H */
