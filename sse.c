/* sse.c - puts the pieces of a streamed reply together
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
#include "verbose.h"
#include "buf.h"
#include "sse.h"

/* A text that grows is an object with this key and an array of its pieces,
 * until everything is there. Adding to a string would copy it every time */
#define PIECES	"\001pieces"

static int is(const json_t *o, const char *key, const char *value) {
	const char *s = json_string_value(json_object_get(o, key));

	return s && !strcmp(s, value);
}

static void add_piece(json_t *o, const char *key, json_t *piece) {
	json_t *old = json_object_get(o, key), *pieces = json_object_get(old, PIECES);

	if (!pieces) {
		pieces = json_array();
		if (json_is_string(old) && json_string_length(old)) json_array_append(pieces, old);
		json_object_set_new(o, key, json_pack("{so}", PIECES, pieces));
	}
	json_array_append(pieces, piece);
}

/* returns j with all pieces joined, takes ownership of j */
static json_t *join(json_t *j) {
	json_t *pieces = json_object_get(j, PIECES), *v;
	const char *key;
	void *tmp;
	size_t i;

	if (pieces) {
		buf_t b = { 0 };
		json_array_foreach(pieces, i, v)
			buf_add(&b, json_string_value(v), json_string_length(v));
		v = json_stringn(b.len?b.data:"", b.len);
		buf_free(&b);
		json_decref(j);
		return v;
	}
	json_object_foreach_safe(j, tmp, key, v)
		if (json_is_object(v) || json_is_array(v))
			json_object_set_new(j, key, join(json_incref(v)));
	json_array_foreach(j, i, v)
		if (json_is_object(v) || json_is_array(v))
			json_array_set_new(j, i, join(json_incref(v)));

	return j;
}

/* the Messages API of Anthropic */

static int anthropic_delta(json_t *block, const json_t *delta) {
	static const char *kinds[][3] = {
		// type, where the piece is, where it belongs
		{ "text_delta", "text", "text" },
		{ "thinking_delta", "thinking", "thinking" },
		{ "signature_delta", "signature", "signature" },
		{ "input_json_delta", "partial_json", "input" },
	};
	json_t *v;

	for (size_t i = 0; i < sizeof(kinds)/sizeof(kinds[0]); i++) {
		if (!is(delta, "type", kinds[i][0])) continue;
		v = json_object_get(delta, kinds[i][1]);
		// some providers send more than we know
		if (!json_is_string(v) || json_object_size(delta) != 2) return -1;
		add_piece(block, kinds[i][2], v);
		return 0;
	}
	if (is(delta, "type", "citations_delta") && (v = json_object_get(delta, "citation"))) {
		json_t *list = json_object_get(block, "citations");
		if (!json_is_array(list)) {
			list = json_array();
			json_object_set_new(block, "citations", list);
		}
		json_array_append(list, v);
		return 0;
	}

	return -1;
}

static int anthropic_event(json_t **reply, json_t *ev) {
	json_t *content = json_object_get(*reply, "content"), *v, *delta;
	size_t index = json_integer_value(json_object_get(ev, "index"));
	const char *key;

	if (is(ev, "type", "ping")) return 0;
	if (is(ev, "type", "error")) {
		if (!*reply) *reply = json_object();
		json_object_set(*reply, "error", json_object_get(ev, "error"));
		return 0;
	}
	if (is(ev, "type", "message_start")) {
		v = json_object_get(ev, "message");
		if (*reply || !json_is_array(json_object_get(v, "content"))) return -1;
		*reply = json_deep_copy(v);
		return 0;
	}
	if (!content) return -1;
	if (is(ev, "type", "content_block_start")) {
		v = json_object_get(ev, "content_block");
		if (index != json_array_size(content) || !json_is_object(v)) return -1;
		json_array_append_new(content, json_deep_copy(v));
		return 0;
	}
	if (is(ev, "type", "content_block_delta"))
		return anthropic_delta(json_array_get(content, index), json_object_get(ev, "delta"));
	if (is(ev, "type", "message_delta")) {
		// everything but the type belongs to the message, usage is a new total
		json_object_foreach(ev, key, delta) {
			if (!strcmp(key, "type")) continue;
			if (!strcmp(key, "delta")) json_object_update(*reply, delta);
			else if (json_is_object(json_object_get(*reply, key)) && json_is_object(delta))
				json_object_update(json_object_get(*reply, key), delta);
			else json_object_set(*reply, key, delta);
		}
		return 0;
	}

	return (is(ev, "type", "content_block_stop") || is(ev, "type", "message_stop"))?0:-1;
}

/* the input of a tool was JSON in pieces */
static void anthropic_finish(json_t *reply) {
	json_t *block, *input;
	size_t i;

	json_array_foreach(json_object_get(reply, "content"), i, block) {
		const char *s = json_string_value(json_object_get(block, "input"));
		// if it is not complete it stays a string
		if (!s) continue;
		if (!*s) input = json_object();
		else input = json_loads(s, JSON_DECODE_ANY|JSON_ALLOW_NUL, NULL);
		if (input) json_object_set_new(block, "input", input);
	}
}

/* Chat Completions, of OpenAI and many others */

static int is_text(const char *key) {
	static const char *keys[] = { "content", "reasoning_content", "reasoning", "refusal",
		"arguments", "thinking", NULL };

	for (const char **k = keys; *k; k++) if (!strcmp(key, *k)) return 1;

	return 0;
}

static json_t *with_index(json_t *list, const json_t *index) {
	json_t *v;
	size_t i;

	json_array_foreach(list, i, v) if (json_equal(json_object_get(v, "index"), index)) return v;
	v = json_object();
	json_object_set(v, "index", (json_t*)index);
	json_array_append_new(list, v);

	return v;
}

static void chat_merge(json_t *to, json_t *from) {
	const char *key;
	json_t *v, *old, *item;
	size_t i;

	json_object_foreach(from, key, v) {
		// a choice has a delta, a complete reply calls that message
		const char *name = strcmp(key, "delta")?key:"message";
		old = json_object_get(to, name);
		if (json_is_null(v) && old) continue;
		if (json_is_string(v) && is_text(key)) add_piece(to, name, v);
		else if (json_is_object(v)) {
			if (!json_is_object(old)) {
				old = json_object();
				json_object_set_new(to, name, old);
			}
			chat_merge(old, v);
		} else if (json_is_array(v) && json_object_get(json_array_get(v, 0), "index")) {
			if (!json_is_array(old)) {
				old = json_array();
				json_object_set_new(to, name, old);
			}
			json_array_foreach(v, i, item)
				chat_merge(with_index(old, json_object_get(item, "index")), item);
		} else if (json_is_array(v) && json_is_array(old)) json_array_extend(old, v);
		else json_object_set_new(to, name, json_deep_copy(v));
	}
}

static int add_event(json_t **reply, json_t *ev) {
	const char *type = json_string_value(json_object_get(ev, "type"));

	if (type && !strncmp(type, "response.", 9)) {
		// the Responses API repeats everything at the end
		if (!strcmp(type, "response.completed") || !strcmp(type, "response.incomplete") ||
				!strcmp(type, "response.failed")) {
			json_decref(*reply);
			*reply = json_incref(json_object_get(ev, "response"));
		}
		return 0;
	}
	if (type) return anthropic_event(reply, ev);
	if (!json_is_array(json_object_get(ev, "choices")) && !json_object_get(ev, "error")) return -1;
	if (!*reply) *reply = json_object();
	chat_merge(*reply, ev);

	return 0;
}

json_t *sse_assemble(const char *s, size_t len) {
	const char *end = s + len;
	json_t *reply = NULL, *ev;
	int bad = 0;

	while (s < end && !bad) {
		const char *nl = memchr(s, '\n', end - s), *next = nl?nl + 1:end;
		size_t n = (nl?nl:end) - s;
		if (n && s[n-1] == '\r') n--;
		if (n >= 5 && !strncmp(s, "data:", 5)) {
			s += 5;
			n -= 5;
			if (n && *s == ' ') {
				s++;
				n--;
			}
			if (n != 6 || strncmp(s, "[DONE]", 6)) {
				ev = json_loadb(s, n, JSON_ALLOW_NUL, NULL);
				// the last event can be cut short, only then it has no newline
				if (ev) bad = add_event(&reply, ev);
				else bad = nl != NULL;
				json_decref(ev);
			}
		} else if (n && *s != ':' && strncmp(s, "event:", 6) && strncmp(s, "id:", 3) &&
				strncmp(s, "retry:", 6)) bad = nl != NULL;
		s = next;
	}
	if (bad || !reply) {
		json_decref(reply);
		return NULL;
	}
	reply = join(reply);
	anthropic_finish(reply);

	return reply;
}

void sse_convert_log(const char *filename) {
	char *line = NULL;
	size_t size = 0;
	ssize_t len;
	FILE *fp = fopen(filename, "r");

	if (!fp) FATAL_errno("opening %s", filename);
	while ((len = getline(&line, &size, fp)) > 0) {
		json_t *j = NULL, *body, *reply = NULL;
		// everything else is copied byte for byte
		if (memmem(line, len > 200?200:len, "\"type\":\"response\"", 17))
			j = json_loadb(line, len, JSON_ALLOW_NUL, NULL);
		body = json_object_get(j, "body");
		if (json_is_string(body)) reply = sse_assemble(json_string_value(body),
				json_string_length(body));
		if (reply) {
			json_object_set_new(j, "body", reply);
			json_dumpf(j, stdout, JSON_COMPACT);
			putchar('\n');
		} else fwrite(line, 1, len, stdout);
		json_decref(j);
	}
	if (ferror(fp)) FATAL_errno("reading %s", filename);
	if (fflush(stdout) || ferror(stdout)) FATAL_errno("writing");
	free(line);
	fclose(fp);
}
