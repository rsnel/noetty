/* http.c - a small web server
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
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include "verbose.h"
#include "buf.h"
#include "http.h"

#define MAX_HEAD	65536
#define MAX_BODY	(48<<20)	// noeta reads at most 64 MB in a line
#define MAX_OUT		(256<<20)	// a browser that does not read
#define MAX_CONNS	200
#define HEAD_TIME	30		// seconds to send a request

struct http_s {
	struct http_s *next;
	int fd, dead, answered;
	time_t since;
	buf_t in, out;
	char *head;		// null terminated, NULL until it is complete
	char *method, *path, *query;
	size_t body, body_len;	// in in
	void *stream;		// arg of http_stream()
};

void (*http_on_head)(http_t*);
void (*http_on_request)(http_t*);
void (*http_on_close)(void*);

static struct {
	int fd;
	http_t *conns;
	size_t n, polled;
} h = { .fd = -1 };

void http_init(int port) {
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port) };
	int on = 1;

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((h.fd = socket(AF_INET, SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK, 0)) < 0)
		FATAL_errno("socket()");
	setsockopt(h.fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	if (bind(h.fd, (struct sockaddr*)&sa, sizeof(sa)) || listen(h.fd, 64))
		FATAL_errno("listening on 127.0.0.1:%d", port);
}

const char *http_method(const http_t *c) {
	return c->method;
}

const char *http_path(const http_t *c) {
	return c->path;
}

static int hex(char c) {
	return isdigit((unsigned char)c)?c - '0':isxdigit((unsigned char)c)?(c|32) - 'a' + 10:-1;
}

char *http_query(const http_t *c, const char *name) {
	size_t len = strlen(name);

	for (const char *s = c->query; s; s = strchr(s, '&'), s = s?s + 1:NULL) {
		char *value, *out;
		if (strncmp(s, name, len) || s[len] != '=') continue;
		s += len + 1;
		value = out = strndup(s, strcspn(s, "&"));
		for (const char *in = value; ; in++) {
			if (*in == '%' && hex(in[1]) >= 0 && hex(in[2]) >= 0) {
				*out++ = 16*hex(in[1]) + hex(in[2]);
				in += 2;
			} else *out++ = *in == '+'?' ':*in;
			if (!*in) return value;
		}
	}

	return NULL;
}

char *http_header(const http_t *c, const char *name) {
	size_t len = strlen(name);
	const char *s = c->head;

	while ((s = strstr(s, "\r\n"))) {
		s += 2;
		if (strncasecmp(s, name, len) || s[len] != ':') continue;
		s += len + 1;
		s += strspn(s, " \t");
		len = strcspn(s, "\r");
		while (len && (s[len-1] == ' ' || s[len-1] == '\t')) len--;
		return strndup(s, len);
	}

	return NULL;
}

const char *http_body(const http_t *c, size_t *len) {
	*len = c->body_len;

	return c->in.data + c->body;
}

void http_reply(http_t *c, int status, const char *type, const char *headers, const void *data, size_t len) {
	if (c->answered) return;
	c->answered = 1;
	// what a model writes must never run in the browser
	buf_printf(&c->out, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
			"Connection: close\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
			"X-Frame-Options: DENY\r\nReferrer-Policy: no-referrer\r\n"
			"Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; "
			"img-src 'self' data: blob:; connect-src 'self'; manifest-src 'self'; base-uri 'none'; "
			"form-action 'none'; frame-ancestors 'none'\r\n%s\r\n",
			status, status < 300?"OK":status < 400?"See Other":"Error", type, len, headers?headers:"");
	buf_add(&c->out, data, len);
}

void http_stream(http_t *c, void *arg) {
	if (c->answered) return;
	c->answered = 1;
	c->stream = arg;
	// no length, it goes on until the connection is closed
	buf_printf(&c->out, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n"
			"Cache-Control: no-store, no-transform\r\nX-Accel-Buffering: no\r\n"
			"X-Content-Type-Options: nosniff\r\n\r\nretry: 1500\n\n");
}

void http_event(http_t *c, unsigned long id, const char *name, const char *data, size_t len) {
	if (c->dead) return;
	if (c->out.len - c->out.pos > MAX_OUT) {
		// it can connect again
		c->dead = 1;
		return;
	}
	if (id) buf_printf(&c->out, "id: %lu\n", id);
	if (name) buf_printf(&c->out, "event: %s\n", name);
	buf_add(&c->out, "data: ", 6);
	buf_add(&c->out, data, len);
	buf_add(&c->out, "\n\n", 2);
}

void http_keep_alive(void) {
	for (http_t *c = h.conns; c; c = c->next) if (c->stream) buf_add(&c->out, ":\n\n", 3);
}

void http_close(http_t *c) {
	c->dead = 1;
}

static void bad(http_t *c, int status, const char *text) {
	http_reply(c, status, "text/plain", NULL, text, strlen(text));
}

static void read_head(http_t *c) {
	char *end = memmem(c->in.data, c->in.len, "\r\n\r\n", 4), *s, *line_end;

	if (!end) {
		if (c->in.len > MAX_HEAD) bad(c, 431, "too large");
		return;
	}
	c->body = end - c->in.data + 4;
	// the last header has its newline too
	c->head = strndup(c->in.data, c->body - 2);
	line_end = strstr(c->head, "\r\n");
	c->method = strndup(c->head, line_end - c->head);
	if (!(c->path = strchr(c->method, ' '))) c->path = c->method + strlen(c->method);
	else *c->path++ = '\0';
	c->path[strcspn(c->path, " ")] = '\0';
	if ((c->query = strchr(c->path, '?'))) *c->query++ = '\0';
	if (*c->path != '/') bad(c, 400, "bad request");
	if ((s = http_header(c, "Transfer-Encoding"))) {
		free(s);
		bad(c, 411, "only with a Content-Length");
	}
	if ((s = http_header(c, "Content-Length"))) {
		c->body_len = strtoul(s, NULL, 10);
		if (!isdigit((unsigned char)*s) || c->body_len > MAX_BODY) bad(c, 413, "too large");
		free(s);
	}
	if (!c->answered) (*http_on_head)(c);
}

static void conn_read(http_t *c) {
	ssize_t n;

	if (c->answered) {
		// nothing more is expected, except that it is closed
		char scratch[4096];
		n = read(c->fd, scratch, sizeof(scratch));
		if (!n || (n < 0 && errno != EAGAIN && errno != EINTR)) c->dead = 1;
		return;
	}
	if ((n = buf_read(&c->in, c->fd)) <= 0) {
		if (!n || errno != EAGAIN) c->dead = 1;
		return;
	}
	if (!c->head) read_head(c);
	if (c->head && !c->answered && c->in.len - c->body >= c->body_len) {
		(*http_on_request)(c);
		if (!c->answered) bad(c, 500, "no answer");
		buf_free(&c->in);
	}
}

static void conn_free(http_t *c) {
	if (c->stream) (*http_on_close)(c->stream);
	close(c->fd);
	buf_free(&c->in);
	buf_free(&c->out);
	free(c->head);
	free(c->method);
	free(c);
	h.n--;
}

size_t http_count(void) {
	return h.n + 1;
}

void http_before(struct pollfd *p) {
	h.polled = h.n;
	*p++ = (struct pollfd){ .fd = h.n < MAX_CONNS?h.fd:-1, .events = POLLIN };
	for (http_t *c = h.conns; c; c = c->next) *p++ = (struct pollfd){ .fd = c->fd,
		.events = POLLIN|(c->out.pos < c->out.len?POLLOUT:0) };
}

void http_after(const struct pollfd *p) {
	int new = p->revents & POLLIN, fd;
	time_t t = time(NULL);
	http_t *c, **cp;

	for (c = h.conns, p++; h.polled; c = c->next, p++, h.polled--) {
		if (p->revents & (POLLIN|POLLHUP|POLLERR)) conn_read(c);
		if (!c->answered && t - c->since > HEAD_TIME*(c->head?10:1)) c->dead = 1;
	}
	for (cp = &h.conns; (c = *cp);) {
		if (!c->dead && c->out.pos < c->out.len && buf_write(&c->out, c->fd)) c->dead = 1;
		if (c->dead || (c->answered && !c->stream && c->out.pos == c->out.len)) {
			*cp = c->next;
			if (!c->dead) shutdown(c->fd, SHUT_WR);
			conn_free(c);
		} else cp = &c->next;
	}
	if (!new || (fd = accept4(h.fd, NULL, NULL, SOCK_CLOEXEC|SOCK_NONBLOCK)) < 0) return;
	c = ecalloc(1, sizeof(*c));
	c->fd = fd;
	c->since = t;
	c->next = h.conns;
	h.conns = c;
	h.n++;
}

void http_free(void) {
	http_t *c;

	while ((c = h.conns)) {
		h.conns = c->next;
		conn_free(c);
	}
	close(h.fd);
	h.fd = -1;
}
