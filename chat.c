/* chat.c - conversations in XMPP group chats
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
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/wait.h>
#include "verbose.h"
#include "buf.h"
#include "chat.h"
#include "sessions.h"
#include "ui.h"
#include "xmpp.h"

#define MAX_MESSAGE	6000	// bytes, longer texts become more messages
#define MAX_QUESTION	60000	// bytes of a call that we show to ask permission
#define MAX_RESULT	2000	// bytes of the output of a tool, with /tools full
#define TOOL_WIDTH	120
#define TOOL_TIME	60	// seconds, after that we tell what it is doing
#define LIST_LENGTH	15
#define RESTART_TIME	10	// seconds

typedef enum tools_e { TOOLS_OFF, TOOLS_SHORT, TOOLS_FULL } tools_t;
static const char *tool_modes[] = { "off", "short", "full" };

typedef struct room_s {
	struct room_s *next;
	char *jid;
	char *id;		// of the session, "" if it is not known yet
	char *key;		// of the talk, if it is running
	char *cwd, *name;
	char *model;		// if you chose one with /model
	tools_t tools;
	int thinking;
	int joined;
	buf_t lines;		// about tools, not sent yet
	time_t since;		// the first of those
	char *last_call;	// the last of those
	size_t last_at;		// starts here in lines
	json_t *early;		// messages from before we were in the room
	json_t *waiting;	// prompts [uuid, text] that the model did not read
	int composing;
	int wants;		// answers for a command of this room
	json_t *asked;		// the question that we have shown
	json_t *answers;	// until now, if it has more than one part
	char *mode;		// the last one that we know
	buf_t errors;		// of noeta, for if it stops
} room_t;

static struct {
	xmpp_config_t *config;
	char *path, *store;
	const char *logdir;
	pid_t pid;
	int in, out;
	buf_t to, from;
	char *muc;		// not NULL: we are online
	char *manage;		// the room for managing
	int manage_joined;
	room_t *rooms;
	json_t *listed;		// the sessions of the last list
	int from_chat;		// what happens now is because of a message
	time_t stopped;
} c = { .in = -1, .out = -1 };

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

static int is(const json_t *o, const char *key, const char *value) {
	return !strcmp(str(o, key), value);
}

static void set_str(char **dst, const char *src) {
	free(*dst);
	*dst = src?estrdup(src):NULL;
}

/* ~ for the home directory */
static char *short_path(const char *path) {
	const char *home = getenv("HOME");
	size_t n = home?strlen(home):0;

	if (n && !strncmp(path, home, n) && (!path[n] || path[n] == '/')) return easprintf("~%s", path + n);
	return estrdup(path);
}

/* remembering the rooms */

static void save(void) {
	json_t *list = json_array(), *all;
	char *tmp = easprintf("%s.new", c.store);

	for (room_t *r = c.rooms; r; r = r->next) if (*r->id)
		json_array_append_new(list, json_pack("{ss,ss,ss,ss,ss,ss,sb}", "room", r->jid, "id", r->id,
					"cwd", r->cwd, "name", r->name, "model",
					r->model?r->model:"", "tools", tool_modes[r->tools],
					"thinking", r->thinking));
	all = json_pack("{ss,so}", "manage", c.manage?c.manage:"", "rooms", list);
	if (json_dump_file(all, tmp, JSON_INDENT(1)) || rename(tmp, c.store))
		WARNING("writing %s: %s", c.store, strerror(errno));
	json_decref(all);
	free(tmp);
}

static tools_t find_tools(const char *s) {
	for (int i = TOOLS_OFF; i <= TOOLS_FULL; i++) if (!strcmp(s, tool_modes[i])) return i;

	return TOOLS_SHORT;
}

static room_t *add_room(const char *jid, const char *id, const char *cwd, const char *name) {
	room_t *r = ecalloc(1, sizeof(*r)), **rp;

	r->jid = estrdup(jid);
	r->id = estrdup(id);
	r->cwd = estrdup(cwd);
	r->name = estrdup(name);
	r->tools = TOOLS_SHORT;
	r->early = json_array();
	r->waiting = json_array();
	for (rp = &c.rooms; *rp; rp = &(*rp)->next);
	*rp = r;

	return r;
}

static void free_room(room_t *r) {
	room_t **rp;

	for (rp = &c.rooms; *rp != r; rp = &(*rp)->next);
	*rp = r->next;
	free(r->jid);
	free(r->id);
	free(r->key);
	free(r->cwd);
	free(r->name);
	free(r->mode);
	free(r->last_call);
	free(r->model);
	buf_free(&r->lines);
	buf_free(&r->errors);
	json_decref(r->early);
	json_decref(r->waiting);
	json_decref(r->asked);
	json_decref(r->answers);
	free(r);
}

static void load(void) {
	json_error_t error;
	json_t *all = json_load_file(c.store, 0, &error), *r;
	size_t i;

	if (!all) {
		if (!access(c.store, F_OK)) FATAL("%s: %s", c.store, error.text);
		return;
	}
	if (*str(all, "manage")) c.manage = estrdup(str(all, "manage"));
	json_array_foreach(json_object_get(all, "rooms"), i, r) {
		room_t *room = add_room(str(r, "room"), str(r, "id"), str(r, "cwd"), str(r, "name"));
		if (*str(r, "model")) room->model = estrdup(str(r, "model"));
		room->tools = find_tools(str(r, "tools"));
		room->thinking = json_is_true(json_object_get(r, "thinking"));
	}
	json_decref(all);
}

/* to the server */

// takes ownership of j
static void command(json_t *j) {
	char *s = j?json_dumps(j, JSON_COMPACT):NULL;

	json_decref(j);
	if (s && c.in >= 0) {
		buf_add(&c.to, s, strlen(s));
		buf_add(&c.to, "\n", 1);
	}
	free(s);
}

static void say_part(const char *to, int chat, const char *s, size_t len) {
	command(json_pack("{ss,ss,ss%,sb}", "do", "say", "to", to, "body", s, len, "chat", chat));
}

/* A long text becomes more messages, at the end of a line if that is possible. A
 * block of code is closed and opened again */
static void say_to(const char *to, int chat, const char *s) {
	int code = 0;

	s += strspn(s, "\n");
	while (*s) {
		size_t len = strlen(s), cut = len;
		buf_t b = { 0 };
		if (len > MAX_MESSAGE) {
			const char *nl = memrchr(s, '\n', MAX_MESSAGE);
			cut = nl && nl > s + MAX_MESSAGE/2?(size_t)(nl + 1 - s):MAX_MESSAGE;
			while (cut > 1 && (s[cut] & 0xc0) == 0x80) cut--;
		}
		if (code) buf_printf(&b, "```\n");
		buf_add(&b, s, cut);
		for (const char *l = s; l && l < s + cut; l = memchr(l, '\n', s + cut - l), l = l?l + 1:NULL)
			if (!strncmp(l, "```", 3)) code = !code;
		s += cut;
		while (b.len && b.data[b.len-1] == '\n') b.data[--b.len] = '\0';
		if (code && *s) buf_printf(&b, "\n```");
		if (b.len) say_part(to, chat, b.data, b.len);
		buf_free(&b);
	}
}

static void say(room_t *r, const char *s) {
	if (r->joined) say_to(r->jid, 0, s);
	else json_array_append_new(r->early, json_string(s));
}

static void sayf(room_t *r, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void sayf(room_t *r, const char *format, ...) {
	va_list ap;
	char *s;

	va_start(ap, format);
	if (vasprintf(&s, format, ap) < 0) FATAL("not enough memory for a message");
	va_end(ap);
	say(r, s);
	free(s);
}

static void join(const char *jid, const char *name, const char *subject) {
	if (c.muc) command(json_pack("{ss,ss,ss,ss}", "do", "join", "room", jid, "name", name,
				"subject", subject));
}

static void join_room(const room_t *r) {
	char *dir = short_path(r->cwd);

	join(r->jid, r->name, dir);
	free(dir);
}

static char *new_jid(const char *prefix) {
	unsigned char r[6];

	// others on the server can try to guess it, or make it first
	if (getrandom(r, sizeof(r), 0) != sizeof(r)) FATAL_errno("getrandom()");
	return easprintf("%s-%02x%02x%02x%02x%02x%02x@%s", prefix, r[0], r[1], r[2], r[3], r[4], r[5], c.muc);
}

/* the last directory, and what it is about */
static char *room_name(const char *cwd, const char *title) {
	const char *base = strrchr(cwd, '/');
	char *text = ui_one_line(title, 60), *s;

	base = base && base[1]?base + 1:cwd;
	s = *text?easprintf("%s: %s", base, text):estrdup(base);
	free(text);

	return s;
}

/* finding things */

static room_t *room_by_jid(const char *jid) {
	room_t *r = c.rooms;

	while (r && strcmp(r->jid, jid)) r = r->next;

	return r;
}

static room_t *room_by_id(const char *id) {
	room_t *r = c.rooms;

	while (r && (!*id || strcmp(r->id, id))) r = r->next;

	return r;
}

static room_t *room_of(const talk_t *t) {
	room_t *r = c.rooms;

	while (r && (!r->key || strcmp(r->key, talk_key(t)))) r = r->next;
	if (!r && (r = room_by_id(talk_id(t)))) set_str(&r->key, talk_key(t));

	return r;
}

static talk_t *talk_of(const room_t *r) {
	talk_t *t = r->key?talk_find(r->key):NULL;

	if (!t && *r->id) t = talk_find(r->id);

	return t && !talk_is_ended(t)?t:NULL;
}

static room_t *make_room(const talk_t *t) {
	char *jid = new_jid("noeta"), *name = room_name(talk_cwd(t), talk_title(t));
	room_t *r = add_room(jid, talk_id(t), talk_cwd(t), name);

	set_str(&r->key, talk_key(t));
	join_room(r);
	save();
	free(jid);
	free(name);

	return r;
}

/* what noeta tells */

/* Markdown to the style of XMPP (XEP-0393): *bold*, _italic_, ~gone~, `code`,
 * and no titles or tables */
static void add_styled(buf_t *b, const char *s) {
	int code = 0, table = 0;

	while (*s) {
		size_t len = strcspn(s, "\n"), skip = strspn(s, " ");
		int bold = 0, open = 0;
		if (!strncmp(s + skip, "```", 3) || !strncmp(s + skip, "~~~", 3)) {
			// only at the start of a line, and without the language
			if (table) buf_printf(b, "```\n");
			table = 0;
			code = !code;
			buf_printf(b, "```");
		} else if (code) buf_add(b, s, len);
		else {
			if ((s[skip] == '|') != table) {
				table = !table;
				buf_printf(b, "```\n");
			}
			if (*s == '#' && s[strspn(s, "#")] == ' ') {
				size_t n = strspn(s, "# ");
				bold = 1;
				s += n;
				len -= n > len?len:n;
				buf_printf(b, "*");
			}
			for (size_t i = 0; i < len; i++) {
				size_t n = strcspn(s + i, "`");
				if (table) {
					buf_add(b, s + i, len - i);
					break;
				}
				// code stays as it is
				if (s[i] == '`' && (n = strcspn(s + i + 1, "`\n")) + i + 1 < len && s[i+1+n] == '`') {
					buf_add(b, s + i, n + 2);
					i += n + 1;
				} else if (s[i] == '*' && s[i+1] == '*' && (open || memmem(s + i + 2, len - i - 2, "**", 2))) {
					open = !open;
					if (!bold) buf_printf(b, "*");
					// ***both***
					i += strspn(s + i, "*") - 1;
				} else if (s[i] == '~' && s[i+1] == '~') {
					buf_printf(b, "~");
					i++;
				} else buf_add(b, s + i, 1);
			}
			if (bold) buf_printf(b, "*");
		}
		s += len;
		if (*s) {
			buf_printf(b, "\n");
			s++;
		}
	}
	if (table || code) buf_printf(b, "%s```", b->len && b->data[b->len-1] != '\n'?"\n":"");
}

/* in a block; the text must not end it */
static void add_code(buf_t *b, const char *s, size_t max) {
	size_t len = strlen(s), all = len;

	if (len > max) {
		len = max;
		while (len && (s[len] & 0xc0) == 0x80) len--;
	}
	buf_printf(b, "```\n");
	for (size_t i = 0; i < len; i++) {
		if (!strncmp(s + i, "```", 3) && (!i || s[i-1] == '\n')) buf_printf(b, " ");
		buf_add(b, s + i, 1);
	}
	buf_printf(b, "%s```", len && s[len-1] == '\n'?"":"\n");
	if (len < all) buf_printf(b, "\n(%zu more bytes)", all - len);
}

static void add_input(buf_t *b, const json_t *input, size_t max) {
	const char *key;
	json_t *v;

	json_object_foreach((json_t*)input, key, v) {
		char *dump = json_is_string(v)?NULL:json_dumps(v, JSON_ENCODE_ANY|JSON_INDENT(2));
		const char *s = dump?dump:json_is_string(v)?json_string_value(v):"";
		if (b->len) buf_printf(b, "\n");
		if (strchr(s, '\n') || strlen(s) > TOOL_WIDTH || !strcmp(key, "command")) {
			buf_printf(b, "%s:\n", key);
			add_code(b, s, max);
		} else buf_printf(b, "%s: %s", key, s);
		free(dump);
	}
}

/* what is not sent yet goes before what we are going to say */
static void flush(room_t *r) {
	if (r->lines.len) say(r, r->lines.data);
	buf_free(&r->lines);
}

static void on_tool(room_t *r, const json_t *call) {
	static const char *keys[] = { "command", "file_path", "path", "pattern", "query", "url",
		"description", "text", NULL };
	const json_t *input = json_object_get(call, "input");
	const char *what = "";
	char *line;

	if (r->tools == TOOLS_OFF || is(call, "name", "AskUserQuestion")) return;
	if (r->tools == TOOLS_FULL) {
		buf_t b = { 0 };
		buf_printf(&b, "*%s*", str(call, "name"));
		add_input(&b, input, MAX_MESSAGE);
		say(r, b.data);
		buf_free(&b);
		return;
	}
	for (const char **k = keys; *k && !*what; k++) what = str(input, *k);
	line = ui_one_line(what, TOOL_WIDTH);
	if (!r->lines.len) r->since = time(NULL);
	set_str(&r->last_call, str(call, "id"));
	r->last_at = r->lines.len;
	buf_printf(&r->lines, "%s> %s: %s", r->lines.len?"\n":"", str(call, "name"), line);
	free(line);
}

static void on_result(room_t *r, const json_t *block) {
	json_t *content = json_object_get(block, "content"), *v;
	buf_t b = { 0 };
	size_t i;

	if (r->tools != TOOLS_FULL) return;
	buf_add(&b, "", 0);
	if (json_is_string(content)) buf_printf(&b, "%s", json_string_value(content));
	json_array_foreach(content, i, v) buf_printf(&b, "%s%s", b.len?"\n":"", str(v, "text"));
	if (b.len) {
		buf_t out = { 0 };
		add_code(&out, b.data, MAX_RESULT);
		say(r, out.data);
		buf_free(&out);
	}
	buf_free(&b);
}

/* one part of a question of the model */
static void show_part(room_t *r) {
	json_t *list = json_object_get(json_object_get(json_object_get(r->asked, "request"), "input"), "questions");
	json_t *q = json_array_get(list, json_object_size(r->answers)), *o;
	buf_t b = { 0 };
	size_t i;

	buf_printf(&b, "*%s*\n", str(q, "question"));
	json_array_foreach(json_object_get(q, "options"), i, o)
		buf_printf(&b, "%zu. %s%s%s\n", i + 1, str(o, "label"), *str(o, "description")?" - ":"",
				str(o, "description"));
	if (i) buf_printf(&b, "Answer with a number%s, or your own text. /no to not answer.",
			json_is_true(json_object_get(q, "multiSelect"))?" or more (1,3)":"");
	else buf_printf(&b, "/no to not answer.");
	say(r, b.data);
	buf_free(&b);
}

static void show_question(room_t *r, const json_t *msg) {
	json_t *req = json_object_get(msg, "request"), *input = json_object_get(req, "input");
	buf_t b = { 0 }, args = { 0 };

	json_decref(r->asked);
	json_decref(r->answers);
	r->answers = NULL;
	r->asked = NULL;
	if (!msg) return;
	// the question tells more about it
	if (r->lines.len && is(req, "tool_use_id", r->last_call)) r->lines.data[r->lines.len = r->last_at] = '\0';
	flush(r);
	r->asked = json_incref((json_t*)msg);
	if (is(req, "tool_name", "AskUserQuestion")) {
		r->answers = json_object();
		show_part(r);
		return;
	}
	buf_printf(&b, "*%s*", *str(req, "title")?str(req, "title"):str(req, "tool_name"));
	add_input(&args, input, MAX_QUESTION);
	if (args.len) buf_printf(&b, "\n%s", args.data);
	if (*str(req, "decision_reason")) buf_printf(&b, "\n%s", str(req, "decision_reason"));
	say(r, b.data);
	// this one must be the last, also if it is long
	say(r, "Allow this? *yes*, *always*, or *no* (you can add why)");
	buf_free(&b);
	buf_free(&args);
}

static void on_assistant(room_t *r, const json_t *msg) {
	json_t *b;
	size_t i;

	json_array_foreach(json_object_get(json_object_get(msg, "message"), "content"), i, b) {
		const char *text = str(b, "text"), *thinking = str(b, "thinking");
		buf_t out = { 0 };
		if (is(b, "type", "tool_use")) on_tool(r, b);
		else if (is(b, "type", "text") && text[strspn(text, " \n")]) {
			flush(r);
			add_styled(&out, text);
			say(r, out.data);
		} else if (r->thinking && thinking[strspn(thinking, " \n")]) {
			flush(r);
			// a quotation
			buf_printf(&out, "Thinking:\n");
			for (const char *s = thinking + strspn(thinking, "\n"); *s; s += strcspn(s, "\n"), s += *s == '\n')
				buf_printf(&out, "> %.*s\n", (int)strcspn(s, "\n"), s);
			say(r, out.data);
		}
		buf_free(&out);
	}
}

static void on_control_response(room_t *r, const json_t *msg) {
	json_t *res = json_object_get(msg, "response"), *body = json_object_get(res, "response"), *v;
	buf_t b = { 0 };
	size_t i;

	// 's' is for the status line, others can come from a web page
	if (str(res, "request_id")[0] != 'u' || !r->wants) return;
	r->wants--;
	if (is(res, "subtype", "error")) sayf(r, "%s", str(res, "error"));
	else if (*str(body, "text")) say(r, str(body, "text"));
	else if (json_object_get(body, "categories")) {
		json_array_foreach(json_object_get(body, "categories"), i, v)
			buf_printf(&b, "%s: %lld\n", str(v, "name"),
					(long long)json_integer_value(json_object_get(v, "tokens")));
		buf_printf(&b, "*%lld of %lld tokens*", (long long)json_integer_value(json_object_get(body, "totalTokens")),
				(long long)json_integer_value(json_object_get(body, "maxTokens")));
		say(r, b.data);
	} else if (json_object_get(body, "models")) {
		buf_printf(&b, "Models, /model NAME for another one:");
		json_array_foreach(json_object_get(body, "models"), i, v) buf_printf(&b, "\n%s", str(v, "value"));
		say(r, b.data);
	}
	buf_free(&b);
}

/* returns 1 if this prompt was waiting */
static int not_waiting(room_t *r, const char *uuid) {
	json_t *w;
	size_t i;

	json_array_foreach(r->waiting, i, w) if (!strcmp(json_string_value(json_array_get(w, 0)), uuid)) {
		json_array_remove(r->waiting, i);
		return 1;
	}

	return 0;
}

static void on_prompt(room_t *r, const json_t *msg) {
	json_t *content = json_object_get(msg, "content"), *v;
	buf_t b = { 0 };
	size_t i;

	buf_add(&b, "", 0);
	if (json_is_string(content)) buf_printf(&b, "%s", json_string_value(content));
	json_array_foreach(content, i, v) buf_printf(&b, "%s%s", b.len?"\n":"", *str(v, "text")?str(v, "text"):"(image)");
	json_array_append_new(r->waiting, json_pack("[ss]", str(msg, "uuid"), b.data));
	// you see your own message already
	if (!c.from_chat) sayf(r, "_From the web page:_\n%s", b.data);
	buf_free(&b);
}

static void on_system(room_t *r, const talk_t *t, const json_t *msg) {
	const char *type = str(msg, "subtype");

	if (!strcmp(type, "init")) {
		set_str(&r->mode, str(msg, "permissionMode"));
		if (strcmp(r->id, talk_id(t))) {
			set_str(&r->id, talk_id(t));
			save();
		}
		if (*str(msg, "noetty_old_model") && !is(msg, "model", str(msg, "noetty_old_model")))
			sayf(r, "This conversation used %s before, now it is %s.", str(msg, "noetty_old_model"),
					str(msg, "model"));
	} else if (!strcmp(type, "noetty_taken")) not_waiting(r, str(msg, "prompt"));
	else if (!strcmp(type, "noetty_cancelled")) {
		if (not_waiting(r, str(msg, "prompt"))) say(r, "Cancelled.");
	} else if (!strcmp(type, "noetty_refused")) {
		not_waiting(r, str(msg, "prompt"));
		sayf(r, "Not sent: according to noeta %s cannot see images. Choose another one with "
				"/model and send it again.", str(msg, "model"));
	} else if (talk_is_replaying(t)) return;
	else if (!strcmp(type, "status") && *str(msg, "permissionMode")) {
		if (r->mode && !is(msg, "permissionMode", r->mode))
			sayf(r, "Permission mode: %s", str(msg, "permissionMode"));
		set_str(&r->mode, str(msg, "permissionMode"));
	} else if (!strcmp(type, "noetty_model")) {
		sayf(r, "Model: %s", str(msg, "model"));
		// noeta forgets it when it stops
		set_str(&r->model, str(msg, "model"));
		save();
	} else if (!strcmp(type, "local_command_output") || !strcmp(type, "informational")) {
		flush(r);
		say(r, str(msg, "content"));
	} else if (!strcmp(type, "compact_boundary")) say(r, "The conversation was compacted.");
}

/* returns 1 if it was a message of ourselves */
static void on_ours(room_t *r, talk_t *t, const json_t *msg) {
	const char *type = str(msg, "subtype");

	if (!strcmp(type, "prompt")) on_prompt(r, msg);
	else if (!strcmp(type, "answered")) {
		if (!c.from_chat && r->asked && is(r->asked, "request_id", str(msg, "request_id")))
			sayf(r, "Answered on the web page: %s", is(msg, "behavior", "deny")?"no":"yes");
		if (!talk_is_ended(t)) show_question(r, talk_question(t));
		else show_question(r, NULL);
	} else if (!strcmp(type, "stderr")) {
		// only of interest if it stops
		if (r->errors.len < MAX_RESULT) buf_printf(&r->errors, "%s\n", str(msg, "text"));
	} else if (!strcmp(type, "ended")) {
		flush(r);
		if (!json_is_true(json_object_get(msg, "asked")))
			sayf(r, "noeta stopped (status %lld).\n%s",
					(long long)json_integer_value(json_object_get(msg, "status")),
					r->errors.len?r->errors.data:"");
		buf_free(&r->errors);
		show_question(r, NULL);
		json_array_clear(r->waiting);
		set_str(&r->key, NULL);
		r->wants = 0;
	}
}

void chat_event(talk_t *t, const json_t *msg) {
	const char *type = str(msg, "type");
	json_t *b;
	room_t *r;
	size_t i;

	if (!c.config) return;
	if (!(r = room_of(t))) {
		// a new conversation from a web page gets a room at the first prompt; one
		// that is continued there only has one if you asked for it here
		if (!c.config->web_rooms || !c.muc || !is(msg, "subtype", "prompt") || talk_was_resumed(t)) return;
		r = make_room(t);
	}
	if (!strcmp(type, "noeweb")) on_ours(r, t, msg);
	else if (!strcmp(type, "system")) on_system(r, t, msg);
	else if (!strcmp(type, "control_request")) {
		// the others wait until this one is answered
		if (!r->asked && talk_question(t)) show_question(r, talk_question(t));
	} else if (!strcmp(type, "control_response")) on_control_response(r, msg);
	else if (!strcmp(type, "noeweb_trouble")) say(r, str(msg, "text"));
	else if (talk_is_replaying(t)) return;
	else if (!strcmp(type, "assistant")) on_assistant(r, msg);
	else if (!strcmp(type, "user")) {
		json_array_foreach(json_object_get(json_object_get(msg, "message"), "content"), i, b)
			if (is(b, "type", "tool_result")) on_result(r, b);
	} else if (!strcmp(type, "result")) {
		flush(r);
		json_array_foreach(json_object_get(msg, "errors"), i, b) sayf(r, "*%s*", json_string_value(b));
		buf_free(&r->errors);
	}
}

/* what you say in the room of a conversation */

static const char *room_help =
	"What you write here goes to the model, also while it is busy: it reads it at its next step.\n"
	"/stop - interrupt what it is doing\n"
	"/cancel [N] - take back a message that it did not read yet\n"
	"/tools off, short or full - what you see of tools\n"
	"/thinking on or off\n"
	"/model [NAME] - use another model, or list them\n"
	"/mode NAME - permission mode: default, acceptEdits, plan, auto, dontAsk or bypassPermissions\n"
	"/context, /cost\n"
	"/close - stop the program, write something to continue\n"
	"Other commands are for noeta, like /compact.";

/* the argument if line is this command, or NULL */
static const char *argument(const char *line, const char *name) {
	size_t n = strlen(name);

	if (strncasecmp(line, name, n) || (line[n] && !isspace((unsigned char)line[n]))) return NULL;

	return line + n + strspn(line + n, " \t\n");
}

/* takes ownership of request */
static void control(room_t *r, talk_t *t, json_t *request) {
	const char *wrong = t?talk_control(t, request):"This conversation is not running, write something first.";

	if (wrong) say(r, wrong);
	else r->wants++;
	json_decref(request);
}

static void cancel(room_t *r, talk_t *t, const char *arg) {
	size_t n = json_array_size(r->waiting), which = *arg?strtoul(arg, NULL, 10):n;
	json_t *w = which?json_array_get(r->waiting, which - 1):NULL;

	if (w) control(r, t, json_pack("{ss,sO}", "subtype", "noetty_cancel", "prompt", json_array_get(w, 0)));
	else say(r, "There is no such message waiting.");
}

static void answer(room_t *r, talk_t *t, json_t *a) {
	const char *wrong;

	json_object_set(a, "request_id", json_object_get(r->asked, "request_id"));
	if ((wrong = talk_answer(t, a))) say(r, wrong);
	json_decref(a);
}

/* returns 0 if text is not an answer */
static int on_answer(room_t *r, talk_t *t, const char *text) {
	static const char *yes[] = { "yes", "y", "ok", "ja", "j", NULL }, *no[] = { "no", "n", "nee", "/no", NULL };
	size_t n = strcspn(text, " \t\n,.:!");
	const char *rest = text + n + strspn(text + n, " \t\n,.:!");

	if (r->answers) {
		json_t *list = json_object_get(json_object_get(json_object_get(r->asked, "request"), "input"),
				"questions"), *q, *options;
		buf_t b = { 0 };
		if (argument(text, "/no")) {
			answer(r, t, json_pack("{ss,ss}", "behavior", "deny", "message", argument(text, "/no")));
			return 1;
		}
		if (*text == '/') return 0;
		q = json_array_get(list, json_object_size(r->answers));
		options = json_object_get(q, "options");
		// numbers, or else your own words
		if (json_array_size(options) && !text[strspn(text, "0123456789, ")]) {
			char *end;
			for (const char *s = text + strspn(text, ", "); *s; s = end + strspn(end, ", ")) {
				unsigned long k = strtoul(s, &end, 10);
				if (k < 1 || k > json_array_size(options)) {
					say(r, "There is no such answer.");
					buf_free(&b);
					return 1;
				}
				buf_printf(&b, "%s%s", b.len?", ":"", str(json_array_get(options, k - 1), "label"));
			}
		}
		json_object_set_new(r->answers, str(q, "question"), json_string(b.len?b.data:text));
		buf_free(&b);
		if (json_object_size(r->answers) < json_array_size(list)) show_part(r);
		else answer(r, t, json_pack("{sO}", "answers", r->answers));
		return 1;
	}
	for (const char **w = yes; *w; w++) if (strlen(*w) == n && !strncasecmp(text, *w, n) && !*rest) {
		answer(r, t, json_pack("{ss}", "behavior", "allow"));
		return 1;
	}
	if (n == 6 && !strncasecmp(text, "always", n) && !*rest) {
		answer(r, t, json_pack("{ss}", "behavior", "always"));
		return 1;
	}
	for (const char **w = no; *w; w++) if (strlen(*w) == n && !strncasecmp(text, *w, n)) {
		answer(r, t, json_pack("{ss,ss}", "behavior", "deny", "message", rest));
		return 1;
	}
	if (*text == '/') return 0;
	say(r, "First answer the question: *yes*, *always*, or *no* (you can add why). /stop interrupts.");

	return 1;
}

static talk_t *start(room_t *r) {
	talk_t *t = talk_start(r->cwd, *r->id?r->id:NULL, r->model, NULL);

	if (t) set_str(&r->key, talk_key(t));
	else sayf(r, "%s: %s", r->cwd, strerror(errno));

	return t;
}

static void prompt(room_t *r, const char *text, json_t *image) {
	talk_t *t = talk_of(r);
	json_t *content;
	const char *wrong;

	if (!t && !(t = start(r))) return;
	if (image) content = json_pack("[O]", image);
	else content = json_string(text);
	if ((wrong = talk_prompt(t, content))) say(r, wrong);
	json_decref(content);
}

static void on_room_line(room_t *r, const char *text) {
	talk_t *t = talk_of(r);
	const char *arg;

	if (t && r->asked && on_answer(r, t, text)) return;
	if (argument(text, "/help")) say(r, room_help);
	else if (argument(text, "/stop")) {
		if (t) talk_interrupt(t);
		else say(r, "Nothing is running.");
	} else if (argument(text, "/close")) {
		if (t) talk_stop(t);
		say(r, "Stopped. Write something to continue.");
	} else if ((arg = argument(text, "/cancel"))) cancel(r, t, arg);
	else if ((arg = argument(text, "/tools"))) {
		int known = 0;
		for (int i = TOOLS_OFF; i <= TOOLS_FULL; i++) known |= !strcasecmp(arg, tool_modes[i]);
		if (known) r->tools = find_tools(arg);
		sayf(r, "Tools: %s%s", tool_modes[r->tools], known?"":" (off, short or full)");
		save();
	} else if ((arg = argument(text, "/thinking"))) {
		r->thinking = *arg?!strcasecmp(arg, "on"):!r->thinking;
		sayf(r, "Thinking: %s", r->thinking?"on":"off");
		save();
	} else if ((arg = argument(text, "/model")))
		control(r, t, *arg?json_pack("{ss,ss}", "subtype", "set_model", "model", arg):
				json_pack("{ss}", "subtype", "list_models"));
	else if ((arg = argument(text, "/mode"))) {
		if (*arg) control(r, t, json_pack("{ss,ss}", "subtype", "set_permission_mode", "mode", arg));
		else sayf(r, "Permission mode: %s", r->mode?r->mode:"as before");
	} else if (argument(text, "/context")) control(r, t, json_pack("{ss}", "subtype", "get_context_usage"));
	else if (argument(text, "/cost")) control(r, t, json_pack("{ss}", "subtype", "get_session_cost"));
	else prompt(r, text, NULL);
}

/* managing */

static const char *manage_help =
	"*list* [TEXT] - the conversations, or only those with this text\n"
	"*new* DIR [PROMPT] - start one in a directory, like: new ~/src/thing fix the tests\n"
	"*open* N - a group chat for number N of the list, that also continues it\n"
	"*close* N - stop its program, you can continue it later\n"
	"*forget* N - remove its group chat, the conversation itself stays\n"
	"*help*\n"
	"Each conversation has its own group chat, /help there tells what you can do.";

typedef struct where_s {
	const char *to;
	int chat;
} where_t;

/* the session that you mean, or NULL */
static json_t *find_listed(where_t w, const char *arg) {
	json_t *s = json_array_get(c.listed, strtoul(arg, NULL, 10) - 1);

	if (!s) say_to(w.to, w.chat, "There is no such number, *list* gives them.");

	return s;
}

static void do_list(where_t w, const char *text) {
	json_t *running = talk_list(), *all = sessions_json(c.logdir), *s, *seen = json_object();
	buf_t b = { 0 };
	size_t i, more = 0;

	json_decref(c.listed);
	c.listed = json_array();
	for (int old = 0; old < 2; old++) json_array_foreach(old?all:running, i, s) {
		const char *title = str(s, "title"), *id = str(s, "id");
		char *dir = short_path(str(s, "cwd")), *line, when[32] = "";
		time_t used = json_integer_value(json_object_get(s, "used"));
		if (json_is_true(json_object_get(s, "ended")) || json_object_get(seen, id) ||
				(*text && !strcasestr(title, text) && !strcasestr(dir, text))) {
			free(dir);
			continue;
		}
		if (*id) json_object_set_new(seen, id, json_true());
		if (json_array_size(c.listed) >= LIST_LENGTH && old) more++;
		else {
			json_array_append(c.listed, s);
			strftime(when, sizeof(when), "%d-%m %H:%M", localtime(&used));
			line = ui_one_line(title, 80);
			buf_printf(&b, "%zu. %s: %s (%s)\n", json_array_size(c.listed), dir, *line?line:"new",
					old?when:json_integer_value(json_object_get(s, "asks"))?"*question*":
					json_is_true(json_object_get(s, "busy"))?"*busy*":"*ready*");
			free(line);
		}
		free(dir);
	}
	if (more) buf_printf(&b, "and %zu older ones, *list* TEXT finds them", more);
	say_to(w.to, w.chat, b.len?b.data:"No conversations.");
	buf_free(&b);
	json_decref(seen);
	json_decref(running);
	json_decref(all);
}

static void do_new(where_t w, const char *arg) {
	size_t n;
	char *dir, *full;
	talk_t *t;
	room_t *r;

	if (*arg == '"' || *arg == '\'') {
		const char *end = strchr(arg + 1, *arg);
		n = end?(size_t)(end - arg - 1):strlen(arg + 1);
		dir = strndup(arg + 1, n);
		arg += n + 1 + (end != NULL);
	} else {
		n = strcspn(arg, " \t\n");
		dir = strndup(arg, n);
		arg += n;
	}
	arg += strspn(arg, " \t\n");
	full = *dir == '~'?easprintf("%s%s", getenv("HOME"), dir + 1):estrdup(dir);
	free(dir);
	if (*full != '/') say_to(w.to, w.chat, "Give the directory, starting with / or ~, like: new ~/src/thing");
	else if (!(t = talk_start(full, NULL, NULL, NULL))) {
		char *s = easprintf("%s: %s", full, strerror(errno));
		say_to(w.to, w.chat, s);
		free(s);
	} else {
		r = make_room(t);
		if (*arg) {
			// so that the room shows what it is about
			sayf(r, "> %s", arg);
			prompt(r, arg, NULL);
		} else sayf(r, "A new conversation in %s. What you write here goes to the model, /help "
				"tells what else you can do.", full);
		say_to(w.to, w.chat, "Started, you are invited to its group chat.");
	}
	free(full);
}

static void do_open(where_t w, const char *arg) {
	json_t *s = find_listed(w, arg);
	const char *id;
	room_t *r;
	talk_t *t;

	if (!s) return;
	id = str(s, "id");
	t = talk_find(*str(s, "key")?str(s, "key"):id);
	if (t && talk_is_ended(t)) t = NULL;
	if (!(r = t?room_of(t):room_by_id(id))) {
		if (t) r = make_room(t);
		else {
			char *jid = new_jid("noeta"), *name = room_name(str(s, "cwd"), str(s, "title"));
			r = add_room(jid, id, *str(s, "cwd")?str(s, "cwd"):getenv("HOME"), name);
			join_room(r);
			save();
			free(jid);
			free(name);
		}
		sayf(r, "This is the conversation \"%s\" in %s. Write something to go on, /help tells "
				"what else you can do.", str(s, "title"), r->cwd);
		if (t && talk_question(t)) show_question(r, talk_question(t));
	} else command(json_pack("{ss,ss}", "do", "invite", "room", r->jid));
	say_to(w.to, w.chat, "You are invited to its group chat.");
}

static void do_close(where_t w, const char *arg) {
	json_t *s = find_listed(w, arg);
	talk_t *t;

	if (!s) return;
	t = talk_find(*str(s, "key")?str(s, "key"):str(s, "id"));
	if (t && !talk_is_ended(t)) {
		talk_stop(t);
		say_to(w.to, w.chat, "Stopped.");
	} else say_to(w.to, w.chat, "That one is not running.");
}

static void do_forget(where_t w, const char *arg) {
	json_t *s = find_listed(w, arg);
	room_t *r;

	if (!s) return;
	if (!(r = room_by_id(str(s, "id")))) {
		say_to(w.to, w.chat, "That one has no group chat.");
		return;
	}
	command(json_pack("{ss,ss}", "do", "destroy", "room", r->jid));
	free_room(r);
	save();
	say_to(w.to, w.chat, "The group chat is removed.");
}

static void on_manage_line(where_t w, const char *text) {
	const char *arg;

	if (*text == '/') text++;
	if ((arg = argument(text, "list")) || (arg = argument(text, "ls"))) do_list(w, arg);
	else if ((arg = argument(text, "new"))) do_new(w, arg);
	else if ((arg = argument(text, "open"))) do_open(w, arg);
	else if ((arg = argument(text, "close"))) do_close(w, arg);
	else if ((arg = argument(text, "forget"))) do_forget(w, arg);
	else say_to(w.to, w.chat, manage_help);
}

/* from the server */

static void on_message(const json_t *msg) {
	const char *jid = str(msg, "room"), *text = str(msg, "body");
	room_t *r = *jid?room_by_jid(jid):NULL;
	int manage = c.manage && !strcmp(jid, c.manage);
	where_t w = { *jid?jid:str(msg, "from"), !*jid };

	if (*jid && !r && !manage) return;
	text += strspn(text, " \t\n");
	if (json_is_true(json_object_get(msg, "encrypted")))
		say_to(w.to, w.chat, "I cannot read this, it is encrypted with OMEMO. Tap the lock and choose "
				"\"Unencrypted\" for this chat. It still goes through TLS to the server.");
	else if (json_is_true(json_object_get(msg, "corrected")))
		say_to(w.to, w.chat, "I do not look at corrections, send it as a new message.");
	else if (!r) on_manage_line(w, text);
	else if (json_object_get(msg, "image")) prompt(r, "", json_object_get(msg, "image"));
	else if (*str(msg, "problem")) sayf(r, "I cannot get this file: %s", str(msg, "problem"));
	else if (*text) on_room_line(r, text);
}

static void on_joined(const json_t *msg) {
	const char *jid = str(msg, "room");
	int created = json_is_true(json_object_get(msg, "created"));
	room_t *r = room_by_jid(jid);
	json_t *s;
	size_t i;

	if (c.manage && !strcmp(jid, c.manage)) {
		c.manage_joined = 1;
		if (created) say_to(jid, 0, manage_help);
	}
	if (!r) return;
	r->joined = 1;
	r->composing = 0;
	json_array_foreach(r->early, i, s) say_to(r->jid, 0, json_string_value(s));
	json_array_clear(r->early);
}

static void on_line(const char *line, size_t len) {
	json_t *msg = json_loadb(line, len, 0, NULL);
	const char *type = str(msg, "type");
	room_t *r;

	if (!strcmp(type, "online")) {
		set_str(&c.muc, str(msg, "muc"));
		fprintf(stderr, "XMPP: connected as %s, group chats on %s\n", c.config->jid, c.muc);
		if (!c.manage) {
			c.manage = new_jid("noeweb");
			save();
		}
		join(c.manage, "noeweb", "Managing conversations with noeta");
		for (r = c.rooms; r; r = r->next) join_room(r);
	} else if (!strcmp(type, "offline")) {
		fprintf(stderr, "XMPP: %s\n", str(msg, "text"));
		set_str(&c.muc, NULL);
		c.manage_joined = 0;
		for (r = c.rooms; r; r = r->next) r->joined = 0;
	} else if (!strcmp(type, "joined")) on_joined(msg);
	else if (!strcmp(type, "failed")) fprintf(stderr, "XMPP: %s: %s\n", str(msg, "room"), str(msg, "text"));
	else if (!strcmp(type, "left")) {
		if ((r = room_by_jid(str(msg, "room")))) r->joined = 0;
	} else if (!strcmp(type, "message")) {
		c.from_chat = 1;
		on_message(msg);
		c.from_chat = 0;
	}
	json_decref(msg);
}

/* the process */

static void run(void) {
	int in[2], out[2];

	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || (c.pid = fork()) < 0) FATAL_errno("starting XMPP");
	if (!c.pid) {
		sigset_t none;
		setsid();
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		if (dup2(in[0], 0) >= 0 && dup2(out[1], 1) >= 0)
			execl(talk_exec, talk_exec, "--xmpp", c.path, NULL);
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	c.in = in[1];
	c.out = out[0];
	fcntl(c.in, F_SETFL, O_NONBLOCK);
}

static void stopped(void) {
	json_t *offline = json_pack("{ss,ss}", "type", "offline", "text", "the connection process stopped");
	char *s = json_dumps(offline, JSON_COMPACT);

	json_decref(offline);
	if (s) on_line(s, strlen(s));
	free(s);
	if (c.in >= 0) close(c.in);
	if (c.out >= 0) close(c.out);
	c.in = c.out = -1;
	while (waitpid(c.pid, NULL, 0) < 0 && errno == EINTR);
	buf_free(&c.to);
	buf_free(&c.from);
	c.stopped = time(NULL);
}

void chat_init(const char *config, const char *state, const char *logdir) {
	if (!(c.config = xmpp_config_read(config))) return;
	if (!xmpp_possible()) FATAL("there is a %s, but this noeweb is compiled without libstrophe: install "
			"libstrophe-dev and do make clean and make", config);
	c.path = realpath(config, NULL);
	c.logdir = logdir;
	c.store = easprintf("%s/xmpp-rooms.json", state);
	load();
	run();
}

size_t chat_count(void) {
	return 2;
}

/* what changes without a message */
static void update(void) {
	for (room_t *r = c.rooms; r; r = r->next) {
		const talk_t *t = talk_of(r);
		int busy = t && talk_is_busy(t);
		char *name;
		if (r->lines.len && time(NULL) - r->since >= TOOL_TIME) flush(r);
		if (!r->joined) continue;
		if (busy != r->composing) {
			r->composing = busy;
			command(json_pack("{ss,ss,ss}", "do", "state", "room", r->jid, "state",
						busy?"composing":"active"));
		}
		if (!t || !*talk_title(t)) continue;
		name = room_name(talk_cwd(t), talk_title(t));
		if (strcmp(name, r->name)) {
			set_str(&r->name, name);
			command(json_pack("{ss,ss,ss}", "do", "name", "room", r->jid, "name", name));
			save();
		}
		free(name);
	}
}

void chat_before(struct pollfd *p) {
	if (c.config) {
		if (c.out < 0 && time(NULL) - c.stopped >= RESTART_TIME) run();
		update();
	}
	p[0] = (struct pollfd){ .fd = c.to.pos < c.to.len?c.in:-1, .events = POLLOUT };
	p[1] = (struct pollfd){ .fd = c.out, .events = POLLIN };
}

void chat_after(const struct pollfd *p) {
	char *nl;

	if (c.out < 0) return;
	if (p[0].revents && buf_write(&c.to, c.in)) {
		stopped();
		return;
	}
	if (!p[1].revents) return;
	if (buf_read(&c.from, c.out) <= 0) {
		stopped();
		return;
	}
	while (c.from.data && (nl = memchr(c.from.data + c.from.pos, '\n', c.from.len - c.from.pos))) {
		size_t len = nl - (c.from.data + c.from.pos);
		on_line(c.from.data + c.from.pos, len);
		buf_consume(&c.from, len + 1);
	}
}

void chat_free(void) {
	if (!c.config) return;
	if (c.in >= 0) {
		// what the conversations said at the end
		fcntl(c.in, F_SETFL, 0);
		alarm(5);
		buf_write(&c.to, c.in);
		stopped();
	}
	while (c.rooms) free_room(c.rooms);
	json_decref(c.listed);
	xmpp_config_free(c.config);
	free(c.path);
	free(c.store);
	free(c.muc);
	free(c.manage);
	memset(&c, 0, sizeof(c));
}
