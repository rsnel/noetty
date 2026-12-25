/* buf.c - a growing buffer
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
#include <unistd.h>
#include "verbose.h"
#include "buf.h"

#define READ_SIZE	65536

void *ecalloc(size_t nmemb, size_t size) {
	void *res = calloc(nmemb, size);
	if (!res) FATAL("allocating %zu blocks of size %zu: %s",
			nmemb, size, strerror(errno));

	return res;
}

char *estrdup(const char *str) {
	char *out = strdup(str);
	if (!out) FATAL("not enough memory to copy string");

	return out;
}

char *easprintf(const char *fmt, ...) {
	char *out;
	va_list ap;

	va_start(ap, fmt);
	if (vasprintf(&out, fmt, ap) < 0) FATAL("not enough memory to print string");
	va_end(ap);

	return out;
}

static void buf_reserve(buf_t *b, size_t len) {
	if (b->pos && b->size - b->len <= len) {
		memmove(b->data, b->data + b->pos, b->len - b->pos);
		b->len -= b->pos;
		b->pos = 0;
	}
	if (b->size - b->len <= len) {
		size_t size = b->size?b->size:256;
		while (size - b->len <= len) size *= 2;
		if (!(b->data = realloc(b->data, size)))
			FATAL("reallocating buffer to %zu bytes", size);
		b->size = size;
	}
}

void buf_add(buf_t *b, const void *data, size_t len) {
	buf_reserve(b, len);
	if (len) memcpy(b->data + b->len, data, len);
	b->len += len;
	b->data[b->len] = '\0';
}

void buf_printf(buf_t *b, const char *fmt, ...) {
	char *s;
	int len;
	va_list ap;

	va_start(ap, fmt);
	if ((len = vasprintf(&s, fmt, ap)) < 0) FATAL("not enough memory to print string");
	va_end(ap);
	buf_add(b, s, len);
	free(s);
}

void buf_consume(buf_t *b, size_t len) {
	b->pos += len;
	if (b->pos == b->len) {
		// one huge line should not cost us memory forever
		if (b->size > 16*READ_SIZE) buf_free(b);
		else b->pos = b->len = 0;
	}
}

void buf_free(buf_t *b) {
	free(b->data);
	memset(b, 0, sizeof(*b));
}

ssize_t buf_read(buf_t *b, int fd) {
	ssize_t ret;

	buf_reserve(b, READ_SIZE);
	do ret = read(fd, b->data + b->len, READ_SIZE); while (ret < 0 && errno == EINTR);
	if (ret > 0) b->len += ret;
	b->data[b->len] = '\0';

	return ret;
}

int buf_write(buf_t *b, int fd) {
	while (b->pos < b->len) {
		ssize_t ret = write(fd, b->data + b->pos, b->len - b->pos);
		if (ret < 0) {
			if (errno == EINTR) continue;
			return (errno == EAGAIN || errno == EWOULDBLOCK)?0:-1;
		}
		buf_consume(b, ret);
	}

	return 0;
}
