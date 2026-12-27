/* calls.c - finds the tool calls of the model in the logs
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
#include <dirent.h>
#include "verbose.h"
#include "buf.h"
#include "calls.h"
#include "sessions.h"
#include "sse.h"

#define MAX_AGE	100	// requests, a result comes in the next one of that agent

/* a call without a result, until now */
typedef struct pending_s {
	struct pending_s *next;
	call_t *call;
	int again;		// the model used this id before
	int age;
} pending_t;

/* the log that we are reading */
typedef struct log_s {
	calls_t *calls;
	const char *name;
	size_t name_len;
	int count;		// calls
	int history;		// what was said before this log is known
	pending_t *pending;
} log_t;

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

static int is(const json_t *o, const char *key, const char *value) {
	return !strcmp(str(o, key), value);
}

const char *call_arg(const call_t *c, const char *key) {
	return str(c->input, key);
}

const char *call_status(const call_t *c) {
	static const char *names[] = { "no result in the log", "ok", "failed or refused",
		"cut short, never done" };

	return names[c->status];
}

/* the arguments are a string with JSON in most APIs, returns a new reference */
static json_t *parse_input(json_t *input) {
	json_t *j;

	if (!json_is_string(input)) return json_incref(input);
	if (!json_string_length(input)) return json_object();
	j = json_loads(json_string_value(input), JSON_ALLOW_NUL, NULL);

	return j?j:json_incref(input);
}

/* if b is a call: its input, or else NULL */
static json_t *get_call(const json_t *b, const char **id, const char **name) {
	json_t *f = json_object_get(b, "function");

	*id = str(b, is(b, "type", "function_call")?"call_id":"id");
	*name = str(f?f:b, "name");
	if (is(b, "type", "tool_use")) return json_object_get(b, "input");
	if (is(b, "type", "function_call")) return json_object_get(b, "arguments");

	return json_object_get(f, "arguments");
}

/* old: from a conversation that is continued, it can be in an earlier log */
static void add_call(log_t *log, const char *id, const char *name, const char *time,
		json_t *input, int old) {
	calls_t *cs = log->calls;
	char key[32];
	call_t *c, *first;
	pending_t *p;

	input = parse_input(input);
	// not all providers have ids that are different every time
	first = cs->list?cs->list[json_integer_value(json_object_get(cs->ids, id))]:NULL;
	if (!json_object_get(cs->ids, id)) first = NULL;
	for (c = old?first:NULL; c; c = c->same)
		if (!strcmp(c->name, name) && json_equal(c->input, input)) break;
	log->count++;
	if (c) json_decref(input);
	else {
		c = ecalloc(1, sizeof(*c));
		snprintf(key, sizeof(key), "/%d", log->count);
		c->ref = easprintf("%.*s%s", (int)log->name_len, log->name, key);
		c->id = estrdup(id);
		c->name = estrdup(name);
		c->time = estrdup(time);
		c->input = input;
		if (!json_is_object(input)) c->status = CALL_CUT;
		if (first) {
			c->same = first->same;
			first->same = c;
		} else json_object_set_new(cs->ids, id, json_integer(cs->n));
		c->index = cs->n;
		if (cs->n == cs->size) {
			cs->size = 2*cs->size + 64;
			if (!(cs->list = realloc(cs->list, cs->size*sizeof(*cs->list))))
				FATAL("not enough memory for the calls");
		}
		cs->list[cs->n++] = c;
	}
	if (c->status != CALL_UNKNOWN || !*id) return;
	p = ecalloc(1, sizeof(*p));
	p->call = c;
	p->again = first && first != c;
	p->next = log->pending;
	log->pending = p;
}

/* the text of a result, that is a string or an array of blocks */
static char *result_text(const json_t *content) {
	buf_t b = { 0 };
	json_t *v;
	size_t i;

	buf_add(&b, "", 0);
	if (json_is_string(content)) buf_printf(&b, "%s", json_string_value(content));
	json_array_foreach(content, i, v) {
		if (*str(v, "text")) buf_printf(&b, "%s%s", b.len?"\n":"", str(v, "text"));
		else buf_printf(&b, "%s(%s)", b.len?"\n":"", str(v, "type"));
	}

	return b.data;
}

/* returns 0 if j is not the result of a call with this id */
static int set_result(call_t *c, const json_t *j) {
	json_t *content;
	int changes = !strcmp(c->name, "Write") || !strcmp(c->name, "Edit");

	if (is(j, "type", "tool_result") && is(j, "tool_use_id", c->id))
		content = json_object_get(j, "content");
	else if (is(j, "role", "tool") && is(j, "tool_call_id", c->id))
		content = json_object_get(j, "content");
	else if (is(j, "type", "function_call_output") && is(j, "call_id", c->id))
		content = json_object_get(j, "output");
	else return 0;
	free(c->result);
	c->result = result_text(content);
	c->status = json_is_true(json_object_get(j, "is_error"))?CALL_FAILED:CALL_OK;
	// only Anthropic has is_error
	if (changes && strncmp(c->result, "The file ", 9) &&
			strncmp(c->result, "File created ", 13)) c->status = CALL_FAILED;

	return 1;
}

/* A request has the whole conversation. Reading all of that, for every
 * request, takes much too long, so we look for the object with the result */
static int find_result(call_t *c, const char *line, size_t len) {
	static const char *partial = "[Partial view, cut to fit the read limit";
	char *quoted = NULL;
	json_t *id = json_string(c->id);
	const char *s = line, *end = line + len, *found = NULL, *o;
	size_t n;

	if (id) quoted = json_dumps(id, JSON_ENCODE_ANY);
	json_decref(id);
	if (!quoted) return 0;
	n = strlen(quoted);
	while ((s = memmem(s, end - s, quoted, n))) {
		// the last one is the newest, if ids are used again
		size_t before = s - line > 20?20:s - line;
		if (memmem(s - before, before, "call_id\"", 8) ||
				memmem(s - before, before, "tool_use_id\"", 12)) found = s;
		s += n;
	}
	free(quoted);
	if (!found) return 0;
	for (o = found; o > line && found - o < 4096; o--) {
		json_t *j;
		int ok;
		if (*o != '{') continue;
		j = json_loadb(o, end - o, JSON_DISABLE_EOF_CHECK|JSON_ALLOW_NUL, NULL);
		ok = set_result(c, j);
		json_decref(j);
		if (!ok) continue;
		// noeta tells this after the results
		if (!strcmp(c->name, "Read") && memmem(found, end - found, partial, strlen(partial)))
			c->partial = 1;
		return 1;
	}

	return 0;
}

/* noeta gives a call another id if the model used that id before, look that up */
static void find_id(log_t *log, call_t *c, const json_t *body) {
	static const char *places[] = { "content", "tool_calls", NULL };
	json_t *items = json_object_get(body, "messages"), *m, *b, *input, *parsed;
	const char *id, *name, *found = NULL;
	size_t i, k;

	if (!items) items = json_object_get(body, "input");
	json_array_foreach(items, i, m) for (const char **p = places; ; p++) {
		// in the Responses API the item itself is the call
		json_t *list = *p?json_object_get(m, *p):NULL;
		for (k = 0; *p?k < json_array_size(list):!k; k++) {
			b = *p?json_array_get(list, k):m;
			if (!(input = get_call(b, &id, &name)) || strcmp(name, c->name)) continue;
			parsed = parse_input(input);
			if (json_equal(parsed, c->input)) found = id;
			json_decref(parsed);
		}
		if (!*p) break;
	}
	if (!found || !strcmp(found, c->id)) return;
	free(c->id);
	c->id = estrdup(found);
	// a session that is continued repeats it with this id
	json_object_set_new(log->calls->ids, found, json_integer(c->index));
}

static void find_results(log_t *log, const char *line, size_t len) {
	json_t *j = NULL;

	pending_t *p, **pp = &log->pending;

	while ((p = *pp)) {
		if (p->again) {
			if (!j) j = json_loadb(line, len, JSON_ALLOW_NUL, NULL);
			find_id(log, p->call, json_object_get(j, "body"));
		}
		if (find_result(p->call, line, len) || ++p->age > MAX_AGE) {
			*pp = p->next;
			free(p);
		} else pp = &p->next;
	}
	json_decref(j);
}

/* the calls in a list of blocks, or whatever has them */
static int add_calls(log_t *log, const char *time, const json_t *list, int old) {
	const char *id, *name;
	json_t *b, *input;
	int n = 0;
	size_t i;

	json_array_foreach(list, i, b) {
		if (!(input = get_call(b, &id, &name))) continue;
		add_call(log, id, name, time, input, old);
		n++;
	}

	return n;
}

static void read_response(log_t *log, const char *line, size_t len) {
	json_t *j = json_loadb(line, len, JSON_ALLOW_NUL, NULL), *body = json_object_get(j, "body"), *v;
	const char *time = str(j, "time");
	size_t i;
	int n;

	if (json_is_string(body)) {
		json_t *reply = sse_assemble(json_string_value(body), json_string_length(body));
		// a reply that did not come as a stream
		if (!reply) reply = json_loadb(json_string_value(body), json_string_length(body),
				JSON_ALLOW_NUL, NULL);
		if (reply) json_object_set_new(j, "body", reply);
		body = json_object_get(j, "body");
	}
	if (json_is_object(body)) {
		n = add_calls(log, time, json_object_get(body, "content"), 0);
		n += add_calls(log, time, json_object_get(body, "output"), 0);
		json_array_foreach(json_object_get(body, "choices"), i, v)
			n += add_calls(log, time, json_object_get(json_object_get(v, "message"),
						"tool_calls"), 0);
		if (n) log->history = 1;
	}
	json_decref(j);
}

/* what was said before this log: a session that is continued */
static void read_history(log_t *log, const char *line, size_t len) {
	json_t *j = json_loadb(line, len, JSON_ALLOW_NUL, NULL), *body = json_object_get(j, "body"), *m;
	char *time = easprintf("before %s", str(j, "time"));
	size_t i;

	json_array_foreach(json_object_get(body, "messages"), i, m) {
		if (!is(m, "role", "assistant")) continue;
		log->history = 1;
		add_calls(log, time, json_object_get(m, "content"), 1);
		add_calls(log, time, json_object_get(m, "tool_calls"), 1);
	}
	if (add_calls(log, time, json_object_get(body, "input"), 1)) log->history = 1;
	free(time);
	json_decref(j);
}

/* the start of a line is ours, there the type can not be something else */
static int is_type(const char *line, size_t len, const char *type) {
	return memmem(line, len > 100?100:len, type, strlen(type)) != NULL;
}

static void read_log(calls_t *calls, const char *path, const char *name) {
	log_t log = { .calls = calls, .name = name, .name_len = strcspn(name, ".") };
	char *line = NULL, *cwd = NULL;
	size_t size = 0;
	ssize_t len;
	int ours = 0;
	FILE *fp = fopen(path, "r");

	if (!fp) return;
	while ((len = getline(&line, &size, fp)) > 0) {
		if (is_type(line, len, "\"type\":\"session\"")) {
			json_t *j = json_loadb(line, len, JSON_ALLOW_NUL, NULL);
			free(cwd);
			cwd = *str(j, "cwd")?estrdup(str(j, "cwd")):NULL;
			json_decref(j);
			ours = cwd && sessions_same_dir(cwd, calls->cwd);
			if (cwd && !ours) break;
		} else if (is_type(line, len, "\"type\":\"request\"")) {
			if (!cwd && (cwd = sessions_cwd(line))) {
				ours = sessions_same_dir(cwd, calls->cwd);
				if (!ours) break;
			}
			if (!ours) continue;
			if (!log.history) read_history(&log, line, len);
			find_results(&log, line, len);
		} else if (ours && is_type(line, len, "\"type\":\"response\"")) read_response(&log, line, len);
	}
	if (ours) calls->logs++;
	while (log.pending) {
		pending_t *p = log.pending;
		log.pending = p->next;
		free(p);
	}
	free(cwd);
	free(line);
	fclose(fp);
}

/* where the session of this log works */
static char *log_cwd(const char *path) {
	char *line = NULL, *cwd = NULL;
	size_t size = 0;
	ssize_t len;
	FILE *fp = fopen(path, "r");

	while (fp && !cwd && (len = getline(&line, &size, fp)) > 0) {
		json_t *j;
		if (!is_type(line, len, "\"type\":\"session\"")) continue;
		j = json_loadb(line, len, JSON_ALLOW_NUL, NULL);
		if (*str(j, "cwd")) cwd = estrdup(str(j, "cwd"));
		json_decref(j);
	}
	free(line);
	if (fp) fclose(fp);

	return cwd;
}

void calls_load(calls_t *calls, const char *logfile) {
	struct dirent **names;
	const char *slash = strrchr(logfile, '/');
	char *dir = slash?strndup(logfile, slash - logfile):estrdup(".");
	int n;

	memset(calls, 0, sizeof(*calls));
	calls->ids = json_object();
	if ((calls->cwd = log_cwd(logfile)) &&
			(n = scandir(dir, &names, sessions_is_log, alphasort)) >= 0) {
		// the names start with the time
		for (int i = 0; i < n; i++) {
			char *path = easprintf("%s/%s", dir, names[i]->d_name);
			read_log(calls, path, names[i]->d_name);
			free(path);
			free(names[i]);
		}
		free(names);
	}
	free(dir);
}

void calls_free(calls_t *calls) {
	for (size_t i = 0; i < calls->n; i++) {
		call_t *c = calls->list[i];
		free(c->ref);
		free(c->id);
		free(c->name);
		free(c->time);
		free(c->result);
		json_decref(c->input);
		free(c);
	}
	free(calls->list);
	free(calls->cwd);
	json_decref(calls->ids);
	memset(calls, 0, sizeof(*calls));
}
