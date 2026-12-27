/* proxy.h - HTTP proxy between noeta and the model, logs everything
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
#ifndef NOETTY_PROXY_H
#define NOETTY_PROXY_H 1

#include <curl/curl.h>

/* listens on 127.0.0.1, forwards to upstream (an URL) and logs every
 * request and response in a new file in logdir */
void proxy_init(const char *upstream, const char *logdir);

/* log a reply as it arrived, in hundreds of pieces */
extern int proxy_raw;

/* the URL to give to noeta instead of upstream */
const char *proxy_url(void);

/* where the requests go: scheme, host and port */
const char *proxy_origin(void);

const char *proxy_logfile(void);

/* number of requests logged so far */
unsigned long proxy_requests(void);

/* NULL, or why the log is incomplete */
const char *proxy_log_error(void);

typedef enum net_state_e { NET_IDLE, NET_CONNECTING, NET_SENDING, NET_WAITING,
	NET_RECEIVING } net_state_t;

typedef struct net_s {
	int active;		// number of requests that are not finished
	net_state_t state;	// of the newest one
	double silence;		// seconds since something happened there
	double in, out;		// bytes per second, all requests together
	int failed;		// the last request that ended did not succeed
} net_t;

void proxy_net(net_t*);

/* NULL, or what went wrong with a request since the last call, to be freed
 * by the caller; noeta tries most of them again, without telling */
char *proxy_trouble(void);

/* add a line to the log that is not a request or a response */
void proxy_log_note(const char *type, const char *key, const char *value);

void proxy_log_session(const char *id, const char *cwd);

/* wait for activity on the n fds in fds or for at most timeout ms, and
 * do the work of the proxy */
void proxy_poll(struct curl_waitfd *fds, unsigned int n, int timeout);

void proxy_free(void);

#endif /* NOETTY_PROXY_H */
