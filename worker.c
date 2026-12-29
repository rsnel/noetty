/* worker.c - noeta for one conversation of noeweb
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
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <jansson.h>
#include "verbose.h"
#include "buf.h"
#include "proxy.h"
#include "worker.h"

#define QUIT_TIME	5	// seconds, after that we do not ask nicely
#define NET_TIME	1	// seconds between two reports

static struct {
	pid_t pid;
	int in, out;
	buf_t to, from;
	size_t scanned;		// of from
	int session, quitting, killed, log_warned;
	double quit_since, net_since;
	int net_active;		// at the last report
} w;

static double now(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

// takes ownership of j
static void tell(json_t *j) {
	char *s = j?json_dumps(j, JSON_COMPACT):NULL;

	json_decref(j);
	if (s) puts(s);
	free(s);
}

static void on_line(const char *line, size_t len) {
	json_t *j;

	// the log has to tell which session it is
	if (!w.session && (j = json_loadb(line, len, JSON_ALLOW_NUL, NULL))) {
		const char *id = json_string_value(json_object_get(j, "session_id")),
		      *cwd = json_string_value(json_object_get(j, "cwd"));
		if (id && cwd) {
			proxy_log_session(id, cwd);
			w.session = 1;
		}
		json_decref(j);
	}
	fwrite(line, 1, len, stdout);
	putchar('\n');
}

static void read_engine(void) {
	buf_t *b = &w.from;
	char *nl;

	if (buf_read(b, w.out) <= 0) {
		if (b->pos < b->len) on_line(b->data + b->pos, b->len - b->pos);
		close(w.out);
		w.out = -1;
		return;
	}
	// a line can be large (images), do not search it over and over
	while (b->data && (nl = memchr(b->data + b->pos + w.scanned, '\n', b->len - b->pos - w.scanned))) {
		size_t len = nl - (b->data + b->pos);
		if (len) on_line(b->data + b->pos, len);
		buf_consume(b, len + 1);
		w.scanned = 0;
	}
	w.scanned = b->data?b->len - b->pos:0;
}

static void report(void) {
	static const char *states[] = { "", "connecting", "sending", "waiting", "receiving" };
	char *trouble = proxy_trouble();
	net_t n;

	if (trouble) tell(json_pack("{ss,ss}", "type", "noeweb_trouble", "text", trouble));
	free(trouble);
	if (proxy_log_error() && !w.log_warned) {
		w.log_warned = 1;
		tell(json_pack("{ss,ss+}", "type", "noeweb_trouble", "text",
					"warning: the log is NOT complete: ", proxy_log_error()));
	}
	proxy_net(&n);
	if (!n.active && !w.net_active) return;
	if (!!n.active == !!w.net_active && now() - w.net_since < NET_TIME) return;
	w.net_since = now();
	w.net_active = n.active;
	tell(json_pack("{ss,si,ss,sf,sf,sf,sb}", "type", "noeweb_net", "active", n.active,
				"state", states[n.state], "silence", n.silence, "in", n.in/1000,
				"out", n.out/1000, "failed", n.failed));
}

static void quit(void) {
	if (w.quitting) return;
	w.quitting = 1;
	w.quit_since = now();
}

int worker_run(const engine_options_t *o, char **args) {
	int status = 0, eof = 0;

	args = engine_prepare(o, args);
	signal(SIGPIPE, SIG_IGN);
	tell(json_pack("{ss,ss,ss}", "type", "noeweb_start", "log", proxy_logfile(),
				"origin", proxy_origin()));
	fflush(stdout);
	w.pid = engine_start(args, &w.in, &w.out, NULL);
	umask(0077);

	while (w.out >= 0) {
		struct curl_waitfd p[3] = { { .fd = w.out, .events = CURL_WAIT_POLLIN } };
		int n = 1, in = -1, tty = -1;

		if (w.in >= 0 && w.to.pos < w.to.len) {
			p[n].fd = w.in;
			p[in = n++].events = CURL_WAIT_POLLOUT;
		}
		if (!eof) {
			p[n].fd = STDIN_FILENO;
			p[tty = n++].events = CURL_WAIT_POLLIN;
		}
		proxy_poll(p, n, w.quitting || w.net_active?1000:60000);
		report();
		if (tty >= 0 && p[tty].revents && buf_read(&w.to, STDIN_FILENO) <= 0) {
			eof = 1;
			quit();
		}
		if (p[0].revents) read_engine();
		if (in >= 0 && p[in].revents && buf_write(&w.to, w.in)) {
			close(w.in);
			w.in = -1;
		}
		if (fflush(stdout)) {
			// noeweb is gone
			w.quit_since -= QUIT_TIME;
			quit();
			clearerr(stdout);
		}
		if (!w.quitting) continue;
		if (w.in >= 0 && w.to.pos == w.to.len) {
			// end of input, noeta stops when its work is done
			close(w.in);
			w.in = -1;
		}
		if (now() - w.quit_since > QUIT_TIME && !w.killed) {
			kill(w.pid, SIGTERM);
			w.killed = 1;
		} else if (now() - w.quit_since > QUIT_TIME + 3) {
			kill(w.pid, SIGKILL);
			break;
		}
	}
	while (waitpid(w.pid, &status, 0) < 0 && errno == EINTR);
	proxy_free();
	engine_free();
	buf_free(&w.to);
	buf_free(&w.from);

	return WIFEXITED(status) && !w.killed?WEXITSTATUS(status):0;
}
