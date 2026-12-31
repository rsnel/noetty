/* talk.c - the conversations that are running, each in a process of its own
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
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/wait.h>
#include "verbose.h"
#include "buf.h"
#include "talk.h"
#include "ui.h"

#define TITLE_WIDTH	200
#define COST_TIME	20	// seconds, noeta reads its whole log to know the cost

/* what an event is replaced by */
typedef enum kind_e {
	KEEP,
	PIECE,		// of a reply, by the reply
	OUTPUT,		// of a command, by its result
	CONTEXT, COST	// by the next one
} kind_t;

typedef struct event_s {
	unsigned long n;
	kind_t kind;
	char *call;		// for OUTPUT
	char *data;
	size_t len;
} event_t;

/* noeta waits for an answer */
typedef struct ask_s {
	struct ask_s *next;
	json_t *msg;
} ask_t;

typedef struct watcher_s {
	struct watcher_s *next;
	struct talk_s *talk;	// or NULL
	http_t *http;
} watcher_t;

struct talk_s {
	struct talk_s *next;
	char key[17];
	pid_t pid;
	int in, out, err;
	buf_t to, from, errs;
	size_t scanned;		// of from
	char *id, *cwd, *title;
	int busy, replaying, ended, stopping, resumed;
	time_t used;
	double cost_since;
	unsigned long nevent, nrequest;
	event_t *events;
	size_t n, size, pieces;
	ask_t *asks;
};

const char *talk_exec, *talk_logdir;
char **talk_args;
void (*talk_changed)(void);
void (*talk_event)(talk_t*, const json_t*);

static talk_t *talks;
static watcher_t *watchers;

static double now(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

static int is(const json_t *o, const char *key, const char *value) {
	return !strcmp(str(o, key), value);
}

/* events */

static void event_free(event_t *e) {
	free(e->call);
	free(e->data);
}

/* forget the events that are replaced now */
static void drop(talk_t *t, kind_t kind, const char *call) {
	size_t k = 0;

	for (size_t i = 0; i < t->n; i++) {
		event_t *e = &t->events[i];
		if (e->kind == kind && (!call || (e->call && !strcmp(e->call, call)))) event_free(e);
		else t->events[k++] = *e;
	}
	t->n = k;
	if (kind == PIECE) t->pieces = 0;
}

/* only for who looks now */
static void send_all(const talk_t *t, unsigned long n, const char *data, size_t len) {
	for (watcher_t *w = watchers; w; w = w->next)
		if (w->talk == t) http_event(w->http, n, NULL, data, len);
}

static void add_event(talk_t *t, kind_t kind, const char *call, const char *data, size_t len) {
	event_t *e;

	if (t->n == t->size) {
		t->size = 2*t->size + 64;
		if (!(t->events = realloc(t->events, t->size*sizeof(*t->events))))
			FATAL("not enough memory for a conversation");
	}
	e = &t->events[t->n++];
	e->n = ++t->nevent;
	e->kind = kind;
	e->call = call?estrdup(call):NULL;
	e->data = ecalloc(len + 1, 1);
	memcpy(e->data, data, len);
	e->len = len;
	if (kind == PIECE) t->pieces++;
	send_all(t, e->n, data, len);
}

// takes ownership of j
static void add_json(talk_t *t, json_t *j) {
	char *s = j?json_dumps(j, JSON_COMPACT):NULL;

	if (s) {
		add_event(t, KEEP, NULL, s, strlen(s));
		(*talk_event)(t, j);
	}
	json_decref(j);
	free(s);
}

/* to noeta */

// takes ownership of j
static void send_json(talk_t *t, json_t *j) {
	char *s = j?json_dumps(j, JSON_COMPACT):NULL;

	json_decref(j);
	if (!s) return;
	buf_add(&t->to, s, strlen(s));
	buf_add(&t->to, "\n", 1);
	free(s);
}

/* why: 'u' a user wants to know, 's' for the status line */
static void send_control(talk_t *t, char why, json_t *request) {
	char id[32];

	snprintf(id, sizeof(id), "%c-%lu", why, ++t->nrequest);
	send_json(t, json_pack("{ss,ss,so}", "type", "control_request", "request_id", id,
				"request", request));
}

static void ask_status(talk_t *t) {
	send_control(t, 's', json_pack("{ss}", "subtype", "get_context_usage"));
	if (t->cost_since && now() - t->cost_since < COST_TIME) return;
	t->cost_since = now();
	send_control(t, 's', json_pack("{ss}", "subtype", "get_session_cost"));
}

static void set_busy(talk_t *t, int busy) {
	t->used = time(NULL);
	if (t->busy == busy) return;
	t->busy = busy;
	(*talk_changed)();
}

static void set_title(talk_t *t, const char *text) {
	if (t->title || !text[strspn(text, " \t\n")]) return;
	t->title = ui_one_line(text, TITLE_WIDTH);
	(*talk_changed)();
}

static void answered(talk_t *t, ask_t *a, const char *behavior) {
	ask_t **ap;

	for (ap = &t->asks; *ap && *ap != a; ap = &(*ap)->next);
	if (*ap) *ap = a->next;
	add_json(t, json_pack("{ss,ss,ss,ss}", "type", "noeweb", "subtype", "answered",
				"request_id", str(a->msg, "request_id"), "behavior", behavior));
	json_decref(a->msg);
	free(a);
	(*talk_changed)();
}

/* from noeta */

static void on_system(talk_t *t, const json_t *msg) {
	const char *type = str(msg, "subtype");

	if (!strcmp(type, "init")) {
		free(t->id);
		t->id = estrdup(str(msg, "session_id"));
		if (*str(msg, "cwd")) {
			free(t->cwd);
			t->cwd = estrdup(str(msg, "cwd"));
		}
		t->replaying = json_is_true(json_object_get(msg, "noetty_replay"));
		ask_status(t);
		(*talk_changed)();
	} else if (!strcmp(type, "noetty_replayed")) t->replaying = 0;
	else if (!strcmp(type, "noetty_prompt")) set_title(t, str(msg, "content"));
	else if (!strcmp(type, "noetty_taken")) set_busy(t, 1);
	else if (!strcmp(type, "noetty_refused")) set_busy(t, json_is_true(json_object_get(msg, "busy")));
	else if (!strcmp(type, "compact_boundary") && !t->replaying) ask_status(t);
}

static void on_ask(talk_t *t, json_t *msg) {
	ask_t *a, **ap;

	if (!is(json_object_get(msg, "request"), "subtype", "can_use_tool")) {
		send_json(t, json_pack("{ss,s{ss,ss,ss}}", "type", "control_response",
				"response", "subtype", "error", "request_id",
				str(msg, "request_id"), "error", "not supported by noeweb"));
		return;
	}
	a = ecalloc(1, sizeof(*a));
	a->msg = json_incref(msg);
	for (ap = &t->asks; *ap; ap = &(*ap)->next);
	*ap = a;
	(*talk_changed)();
}

static void on_line(talk_t *t, const char *line, size_t len) {
	json_t *msg = json_loadb(line, len, JSON_ALLOW_NUL, NULL), *b;
	const char *type = str(msg, "type"), *sub = str(msg, "subtype");
	kind_t kind = KEEP;
	const char *call = NULL;
	size_t i;

	if (!json_is_object(msg)) {
		char *text = strndup(line, len > 2000?2000:len);
		json_decref(msg);
		// noeta -p only gives JSON
		add_json(t, json_pack("{ss,ss,ss}", "type", "noeweb", "subtype", "stderr", "text", text));
		free(text);
		return;
	}
	if (!strcmp(type, "noeweb_net")) {
		send_all(t, 0, line, len);
		goto out;
	} else if (!strcmp(type, "tool_progress")) goto out;
	else if (!strcmp(type, "stream_event") || !strcmp(sub, "noetty_args")) {
		kind = PIECE;
		if (!t->replaying) set_busy(t, 1);
	} else if (!strcmp(type, "assistant") || !strcmp(sub, "noetty_cut")) {
		if (t->pieces) drop(t, PIECE, NULL);
	} else if (!strcmp(sub, "noetty_output")) {
		kind = OUTPUT;
		call = str(msg, "call");
	} else if (!strcmp(type, "user")) {
		json_array_foreach(json_object_get(json_object_get(msg, "message"), "content"), i, b)
			if (is(b, "type", "tool_result")) drop(t, OUTPUT, str(b, "tool_use_id"));
	} else if (!strcmp(type, "result")) {
		if (t->pieces) drop(t, PIECE, NULL);
		if (!t->replaying) {
			set_busy(t, 0);
			ask_status(t);
		}
	} else if (!strcmp(type, "control_response")) {
		json_t *r = json_object_get(msg, "response"), *body = json_object_get(r, "response");
		if (str(r, "request_id")[0] == 's') {
			if (is(r, "subtype", "error")) goto out;
			kind = json_object_get(body, "totalTokens")?CONTEXT:COST;
			drop(t, kind, NULL);
		}
	} else if (!strcmp(type, "control_request")) on_ask(t, msg);
	else if (!strcmp(type, "system")) on_system(t, msg);
	add_event(t, kind, call, line, len);
	if (kind != PIECE) (*talk_event)(t, msg);
out:
	json_decref(msg);
}

static void read_out(talk_t *t) {
	buf_t *b = &t->from;
	char *nl;

	if (buf_read(b, t->out) <= 0) {
		close(t->out);
		t->out = -1;
		return;
	}
	while (b->data && (nl = memchr(b->data + b->pos + t->scanned, '\n', b->len - b->pos - t->scanned))) {
		size_t len = nl - (b->data + b->pos);
		if (len) on_line(t, b->data + b->pos, len);
		buf_consume(b, len + 1);
		t->scanned = 0;
	}
	t->scanned = b->data?b->len - b->pos:0;
}

static void read_err(talk_t *t) {
	buf_t *b = &t->errs;
	char *nl;

	if (buf_read(b, t->err) <= 0) {
		if (b->pos < b->len) buf_add(b, "\n", 1);
		close(t->err);
		t->err = -1;
	}
	while (b->data && (nl = memchr(b->data + b->pos, '\n', b->len - b->pos))) {
		size_t len = nl - (b->data + b->pos);
		*nl = '\0';
		// steer.py joins no agent, that is how it should be
		if (len && !strstr(b->data + b->pos, "'noetty_steer' joins no agent"))
			add_json(t, json_pack("{ss,ss,ss}", "type", "noeweb", "subtype", "stderr",
						"text", b->data + b->pos));
		buf_consume(b, len + 1);
	}
}

static int is_gone(pid_t pid) {
	siginfo_t info = { 0 };

	return !waitid(P_PID, pid, &info, WEXITED|WNOWAIT|WNOHANG) && info.si_pid;
}

/* everything that we wanted to know is read */
static void ended(talk_t *t) {
	int status = 0;

	while (waitpid(t->pid, &status, 0) < 0 && errno == EINTR);
	t->ended = 1;
	if (t->in >= 0) close(t->in);
	t->in = -1;
	while (t->asks) answered(t, t->asks, "deny");
	add_json(t, json_pack("{ss,ss,si,sb}", "type", "noeweb", "subtype", "ended", "status",
				WIFEXITED(status)?WEXITSTATUS(status):128 + WTERMSIG(status),
				"asked", t->stopping));
	t->busy = 0;
	(*talk_changed)();
}

/* what the web pages can do */

talk_t *talk_start(const char *cwd, const char *resume, const char *model, const char *mode) {
	int in[2], out[2], err[2], wrong[2], problem = 0, n = 0, count = 0;
	unsigned char r[8];
	const char **args;
	ssize_t got;
	talk_t *t, **tp;

	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC) || pipe2(wrong, O_CLOEXEC) ||
			getrandom(r, sizeof(r), 0) != sizeof(r)) FATAL_errno("starting a conversation");
	while (talk_args[count]) count++;
	args = ecalloc(count + 10, sizeof(*args));
	args[n++] = talk_exec;
	args[n++] = "--worker";
	args[n++] = resume?resume:"";
	for (int i = 0; i < count; i++) args[n++] = talk_args[i];
	if (model) {
		args[n++] = "--model";
		args[n++] = model;
	}
	if (mode) {
		args[n++] = "--permission-mode";
		args[n++] = mode;
	}

	t = ecalloc(1, sizeof(*t));
	if ((t->pid = fork()) < 0) FATAL_errno("fork()");
	if (!t->pid) {
		sigset_t none;
		// ctrl-c is for us, we tell the workers
		setsid();
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGPIPE, SIG_DFL);
		if (!chdir(cwd) && dup2(in[0], 0) >= 0 && dup2(out[1], 1) >= 0 && dup2(err[1], 2) >= 0) {
			setenv("PWD", cwd, 1);
			execv(talk_exec, (char**)args);
		}
		problem = errno;
		if (write(wrong[1], &problem, sizeof(problem)) < 0) {}
		_exit(127);
	}
	free(args);
	close(in[0]);
	close(out[1]);
	close(err[1]);
	close(wrong[1]);
	// nothing comes if the exec succeeds
	while ((got = read(wrong[0], &problem, sizeof(problem))) < 0 && errno == EINTR);
	close(wrong[0]);
	if (got > 0) {
		waitpid(t->pid, NULL, 0);
		close(in[1]);
		close(out[0]);
		close(err[0]);
		free(t);
		errno = problem;
		return NULL;
	}
	t->in = in[1];
	t->out = out[0];
	t->err = err[0];
	fcntl(t->in, F_SETFL, O_NONBLOCK);
	for (int i = 0; i < 8; i++) sprintf(t->key + 2*i, "%02x", r[i]);
	t->cwd = estrdup(cwd);
	t->id = estrdup(resume?resume:"");
	t->resumed = resume != NULL;
	t->used = time(NULL);
	for (tp = &talks; *tp; tp = &(*tp)->next);
	*tp = t;
	(*talk_changed)();

	return t;
}

talk_t *talk_find(const char *key) {
	talk_t *t = talks;

	// also with the ID of noeta, but not one that ended
	while (t && strcmp(t->key, key) && (t->ended || !*key || strcmp(t->id, key))) t = t->next;

	return t;
}

const char *talk_key(const talk_t *t) {
	return t->key;
}

const char *talk_id(const talk_t *t) {
	return t->id;
}

const char *talk_cwd(const talk_t *t) {
	return t->cwd;
}

const char *talk_title(const talk_t *t) {
	return t->title?t->title:"";
}

int talk_is_replaying(const talk_t *t) {
	return t->replaying;
}

int talk_is_busy(const talk_t *t) {
	return t->busy && !t->asks;
}

int talk_is_ended(const talk_t *t) {
	return t->ended || t->stopping;
}

int talk_was_resumed(const talk_t *t) {
	return t->resumed;
}

const json_t *talk_question(const talk_t *t) {
	return t->asks?t->asks->msg:NULL;
}

json_t *talk_list(void) {
	json_t *list = json_array();

	for (talk_t *t = talks; t; t = t->next) {
		int asks = 0;
		for (ask_t *a = t->asks; a; a = a->next) asks++;
		json_array_append_new(list, json_pack("{ss,ss,ss,ss,sb,si,sb,sI}", "key", t->key, "id", t->id,
					"cwd", t->cwd, "title", t->title?t->title:"", "busy", t->busy,
					"asks", asks, "ended", t->ended, "used", (json_int_t)t->used));
	}

	return list;
}

const char *talk_prompt(talk_t *t, json_t *content) {
	const char *text = json_string_value(content);
	json_t *b;
	char uuid[48];
	size_t i;

	if (t->ended) return "this conversation is not running";
	json_array_foreach(content, i, b) if (!text && *str(b, "text")) text = str(b, "text");
	if (!text && !json_array_size(content)) return "the prompt is empty";
	snprintf(uuid, sizeof(uuid), "noeweb-%s-%lu", t->key, ++t->nrequest);
	add_json(t, json_pack("{ss,ss,ss,sO}", "type", "noeweb", "subtype", "prompt", "uuid", uuid,
				"content", content));
	send_json(t, json_pack("{ss,ss,s{ss,sO}}", "type", "user", "uuid", uuid,
				"message", "role", "user", "content", content));
	if (text) set_title(t, text);
	t->used = time(NULL);

	return NULL;
}

const char *talk_control(talk_t *t, json_t *request) {
	static const char *allowed[] = { "set_model", "set_permission_mode", "get_context_usage",
		"get_session_cost", "list_models", "noetty_cancel", NULL };
	const char *type = str(request, "subtype");

	if (t->ended) return "this conversation is not running";
	for (const char **a = allowed; *a; a++) if (!strcmp(type, *a)) {
		send_control(t, 'u', json_incref(request));
		if (!strcmp(type, "set_model")) ask_status(t);
		return NULL;
	}

	return "unknown request";
}

static void send_answer(talk_t *t, ask_t *a, const char *behavior, json_t *response) {
	send_json(t, json_pack("{ss,s{ss,ss,so}}", "type", "control_response", "response",
				"subtype", "success", "request_id", str(a->msg, "request_id"),
				"response", response));
	answered(t, a, behavior);
}

const char *talk_answer(talk_t *t, const json_t *answer) {
	const char *behavior = str(answer, "behavior");
	json_t *input, *answers = json_object_get(answer, "answers");
	ask_t *a = t->asks;

	while (a && strcmp(str(a->msg, "request_id"), str(answer, "request_id"))) a = a->next;
	if (!a) return "this question is already answered";
	// what is allowed is what noeta asked, the browser does not change it
	input = json_object_get(json_object_get(a->msg, "request"), "input");
	if (json_is_object(answers)) {
		input = json_deep_copy(input);
		json_object_set(input, "answers", answers);
		send_answer(t, a, "allow", json_pack("{ss,so}", "behavior", "allow", "updatedInput", input));
	} else if (!strcmp(behavior, "allow"))
		send_answer(t, a, "allow", json_pack("{ss,sO}", "behavior", "allow", "updatedInput", input));
	else if (!strcmp(behavior, "always"))
		send_answer(t, a, "always", json_pack("{ss,sO,s[{ss}]}", "behavior", "allow",
					"updatedInput", input, "updatedPermissions", "type", "addRules"));
	else if (!strcmp(behavior, "deny"))
		send_answer(t, a, "deny", json_pack("{ss,ss,sb}", "behavior", "deny", "message",
					str(answer, "message"), "interrupt", 0));
	else return "unknown answer";
	t->used = time(NULL);

	return NULL;
}

void talk_interrupt(talk_t *t) {
	if (t->ended) return;
	while (t->asks) send_answer(t, t->asks, "deny", json_pack("{ss,ss,sb}", "behavior", "deny",
				"message", "", "interrupt", 1));
	send_control(t, 's', json_pack("{ss}", "subtype", "interrupt"));
}

static void talk_delete(talk_t *t) {
	talk_t **tp;

	for (tp = &talks; *tp != t; tp = &(*tp)->next);
	*tp = t->next;
	for (watcher_t *w = watchers; w; w = w->next) if (w->talk == t) w->talk = NULL;
	for (size_t i = 0; i < t->n; i++) event_free(&t->events[i]);
	while (t->asks) {
		ask_t *a = t->asks;
		t->asks = a->next;
		json_decref(a->msg);
		free(a);
	}
	free(t->events);
	buf_free(&t->to);
	buf_free(&t->from);
	buf_free(&t->errs);
	free(t->id);
	free(t->cwd);
	free(t->title);
	free(t);
	(*talk_changed)();
}

void talk_stop(talk_t *t) {
	if (t->ended) {
		talk_delete(t);
		return;
	}
	if (t->busy || t->asks) talk_interrupt(t);
	// the input is closed when all of it is written, then the worker stops
	t->stopping = 1;
}

/* browsers */

void talk_watch(talk_t *t, http_t *c, unsigned long from) {
	watcher_t *w = ecalloc(1, sizeof(*w));

	w->talk = t;
	w->http = c;
	w->next = watchers;
	watchers = w;
	http_stream(c, w);
	for (size_t i = 0; t && i < t->n; i++) if (t->events[i].n > from)
		http_event(c, t->events[i].n, NULL, t->events[i].data, t->events[i].len);
	if (t) http_event(c, 0, "ready", "{}", 2);
}

void talk_watch_none(http_t *c) {
	talk_watch(NULL, c, 0);
}

void talk_unwatch(void *arg) {
	watcher_t **wp;

	for (wp = &watchers; *wp && *wp != arg; wp = &(*wp)->next);
	if (!*wp) return;
	*wp = (*wp)->next;
	if (((watcher_t*)arg)->talk) ((watcher_t*)arg)->talk->used = time(NULL);
	free(arg);
}

void talk_broadcast(const char *name, const char *data) {
	for (watcher_t *w = watchers; w; w = w->next) http_event(w->http, 0, name, data, strlen(data));
}

/* the main loop */

size_t talk_count(void) {
	size_t n = 0;

	for (talk_t *t = talks; t; t = t->next) n += 3;

	return n;
}

void talk_before(struct pollfd *p) {
	for (talk_t *t = talks; t; t = t->next) {
		if (t->stopping && t->in >= 0 && t->to.pos == t->to.len) {
			close(t->in);
			t->in = -1;
		}
		// poll() skips a negative fd
		*p++ = (struct pollfd){ .fd = t->to.pos < t->to.len?t->in:-1, .events = POLLOUT };
		*p++ = (struct pollfd){ .fd = t->out, .events = POLLIN };
		*p++ = (struct pollfd){ .fd = t->err, .events = POLLIN };
	}
}

/* no conversation may start or go away between talk_before() and this */
void talk_after(const struct pollfd *p) {
	for (talk_t *t = talks; t; t = t->next, p += 3) {
		if (t->ended) continue;
		if (p[0].revents && buf_write(&t->to, t->in)) {
			close(t->in);
			t->in = -1;
		}
		if (p[1].revents) read_out(t);
		if (p[2].revents) read_err(t);
		// a command that noeta left behind can keep stderr open
		if (t->out < 0 && (t->err < 0 || is_gone(t->pid))) {
			if (t->err >= 0) {
				fcntl(t->err, F_SETFL, O_NONBLOCK);
				read_err(t);
				if (t->err >= 0) close(t->err);
				t->err = -1;
			}
			ended(t);
		}
	}
}

void talk_expire(int idle) {
	for (talk_t *t = talks, *next; t; t = next) {
		watcher_t *w = watchers;
		next = t->next;
		while (w && w->talk != t) w = w->next;
		if (w) continue;
		// after that it is in the list of earlier ones
		if (t->ended && t->stopping) talk_delete(t);
		else if (idle && !t->ended && !t->busy && !t->asks && !t->stopping &&
				time(NULL) - t->used >= idle) talk_stop(t);
	}
}

void talk_free(void) {
	for (talk_t *t = talks; t; t = t->next) if (!t->ended) talk_stop(t);
	for (int running = 1; running; ) {
		struct pollfd *p = ecalloc(talk_count() + 1, sizeof(*p));
		talk_before(p);
		// the worker kills noeta if that takes too long
		poll(p, talk_count(), 1000);
		talk_after(p);
		free(p);
		running = 0;
		for (talk_t *t = talks; t; t = t->next) running |= !t->ended;
	}
	while (talks) talk_delete(talks);
}
