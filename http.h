/* http.h - a small web server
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
#ifndef NOETTY_HTTP_H
#define NOETTY_HTTP_H 1

#include <stddef.h>
#include <poll.h>

/* Only for this computer: it listens on 127.0.0.1, a real web server has to be
 * in front of it for others. One request per connection */
typedef struct http_s http_t;

/* Called when the headers are in, answer the request to refuse it. If it is not
 * answered then on_request is called when the body is complete too */
extern void (*http_on_head)(http_t*);
extern void (*http_on_request)(http_t*);

/* the connection of a stream is gone, arg is from http_stream() */
extern void (*http_on_close)(void *arg);

void http_init(int port);

/* call these around poll() */
size_t http_count(void);
void http_before(struct pollfd*);
void http_after(const struct pollfd*);

const char *http_method(const http_t*);

/* without the query, not decoded */
const char *http_path(const http_t*);

/* a variable in the query, decoded, or NULL; to be freed by the caller */
char *http_query(const http_t*, const char *name);

/* the value of a header, or NULL; to be freed by the caller */
char *http_header(const http_t*, const char *name);

const char *http_body(const http_t*, size_t *len);

/* headers: complete lines with \r\n, or NULL */
void http_reply(http_t*, int status, const char *type, const char *headers, const void*, size_t);

/* do not end the connection, send events. arg must not be NULL */
void http_stream(http_t*, void *arg);

/* id 0: none. name NULL: the default. data must be one line */
void http_event(http_t*, unsigned long id, const char *name, const char *data, size_t len);

/* so that nobody between us and the browser thinks that it is dead */
void http_keep_alive(void);

void http_close(http_t*);

void http_free(void);

#endif /* NOETTY_HTTP_H */
