/* mcp.c - lets the agent search the logs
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
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include "verbose.h"
#include "buf.h"
#include "calls.h"
#include "mcp.h"
#include "ui.h"

/* noeta talks to us in JSON-RPC, one object per line. It starts us once per
 * session, and we read the logs again for every question: they grow, and it
 * would be a waste to keep them in memory. */

#define MAX_TEXT	20000	// bytes in one answer, they fill the context
#define MAX_FILES	100
#define MAX_FOUND	20	// calls, if the agent does not say how many
#define MAX_LINES	3	// that match, per call
#define LINE_WIDTH	160
#define MAX_STEPS	40

static const char *instructions =
	"All earlier work in this directory is in a log, also of other sessions and of what is no "
	"longer in the context. If a file or an edit that you made is lost (deleted, overwritten, "
	"undone), get it back with recover_file, or find it with list_files and search_calls, "
	"before you write it again.";

/* arguments: name, type, needed, description */
typedef struct arg_s {
	const char *name, *type, *text;
	int needed;
} arg_t;

typedef struct mcp_tool_s {
	const char *name, *text, *hint;
	arg_t args[6];
	// returns if it went well
	int (*run)(const calls_t*, const json_t *args, const char *logfile, buf_t*);
} mcp_tool_t;

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

static long long number(const json_t *o, const char *key, long long otherwise) {
	const json_t *v = json_object_get(o, key);

	// models like to give numbers as strings
	if (json_is_string(v)) return atoll(json_string_value(v));
	return json_is_number(v)?(long long)json_number_value(v):otherwise;
}

static const char *call_file(const call_t *c) {
	const char *s = call_arg(c, "file_path");

	return *s?s:call_arg(c, "notebook_path");
}

/* a file can be given by its complete path, or by the end of it */
static int is_file(const char *file, const char *path) {
	size_t n = strlen(file), len;

	if (!strncmp(path, "./", 2)) path += 2;
	len = strlen(path);
	if (!len || len > n || strcmp(file + n - len, path)) return 0;

	return len == n || *path == '/' || file[n-len-1] == '/';
}

static int is_change(const call_t *c) {
	return !strcmp(c->name, "Write") || !strcmp(c->name, "Edit") || !strcmp(c->name, "MultiEdit") ||
		!strcmp(c->name, "NotebookEdit");
}

/* our own calls have what the agent searches, they are of no use */
static int is_ours(const call_t *c) {
	return !strncmp(c->name, "mcp__noetty__", 13);
}

/* relative to the directory of the session */
static int exists(const calls_t *cs, const char *file) {
	char *path = *file == '/'?estrdup(file):easprintf("%s/%s", cs->cwd, file);
	int ret = !access(path, F_OK);

	free(path);

	return ret;
}

static void add_line(buf_t *out, const char *s, size_t len) {
	char *text = strndup(s, len), *line = ui_one_line(text, LINE_WIDTH);

	buf_add(out, line, strlen(line));
	free(text);
	free(line);
}

/* list_files */

typedef struct file_s {
	const char *path;
	int writes, edits, reads;
	const call_t *last, *change;	// the last one
	size_t when;			// of change, or else of last
} file_t;

/* what you changed first, the last one on top */
static int by_use(const void *a, const void *b) {
	const file_t *f = a, *g = b;

	if (!f->change != !g->change) return !f->change - !g->change;
	return (f->when < g->when) - (f->when > g->when);
}

static int run_files(const calls_t *cs, const json_t *args, const char *logfile, buf_t *out) {
	file_t *files = ecalloc(cs->n + 1, sizeof(*files));
	json_t *index = json_object();
	const char *part = str(args, "path");
	int missing = json_is_true(json_object_get(args, "only_missing"));
	size_t n = 0, shown = 0, found = 0;

	for (size_t i = 0; i < cs->n; i++) {
		const call_t *c = cs->list[i];
		const char *path = call_file(c);
		int change = is_change(c);
		file_t *f;
		json_t *k;
		if (!*path || (!change && strcmp(c->name, "Read")) || !strstr(path, part)) continue;
		if (c->status == CALL_FAILED || c->status == CALL_CUT) continue;
		if (!(k = json_object_get(index, path))) {
			json_object_set_new(index, path, json_integer(n));
			f = &files[n++];
			f->path = path;
		} else f = &files[json_integer_value(k)];
		if (!strcmp(c->name, "Write")) f->writes++;
		else if (change) f->edits++;
		else f->reads++;
		if (change || !f->change) f->when = i;
		if (change) f->change = c;
		f->last = c;
	}
	json_decref(index);
	qsort(files, n, sizeof(*files), by_use);
	for (size_t i = 0; i < n; i++) {
		file_t *f = &files[i];
		int there = exists(cs, f->path);
		if (missing && there) continue;
		if (++found > MAX_FILES) continue;
		shown++;
		buf_printf(out, "%s%s\n  %d writes, %d edits, %d reads, last %s at %s (%s)\n", f->path,
				there?"":"  NOT THERE NOW", f->writes, f->edits, f->reads,
				f->change?f->change->name:"Read", (f->change?f->change:f->last)->time,
				(f->change?f->change:f->last)->ref);
	}
	free(files);
	if (found > shown) buf_printf(out, "%zu more files, use path to see them\n", found - shown);
	if (!found) buf_printf(out, "no such files in %d logs of %s\n", cs->logs, cs->cwd);

	return 1;
}

/* search_calls */

/* the lines of s that have text in them, returns how many there are */
static int find_lines(const char *key, const char *s, const char *text, buf_t *out, int *shown) {
	int n = 0;

	while ((s = strcasestr(s, text))) {
		const char *line = s, *start = s, *end = s + strcspn(s, "\n");
		// strcasestr() can match at the very end
		while (line > start - LINE_WIDTH/2 && line[-1] != '\n' && line[-1]) line--;
		while ((*line & 0xc0) == 0x80) line++;
		if ((*shown)++ < MAX_LINES) {
			buf_printf(out, "  %s: ", key);
			add_line(out, line, end - line);
			buf_printf(out, "\n");
		}
		n++;
		if (!*end) break;
		s = end + 1;
	}

	return n;
}

static int search_value(const char *key, const json_t *v, const char *text, buf_t *out, int *shown) {
	const char *k;
	json_t *item;
	size_t i;
	int n = 0;

	if (json_is_string(v)) {
		// find_lines() looks at the byte before the start
		char *copy = easprintf("\n%s", json_string_value(v));
		n = find_lines(key, copy + 1, text, out, shown);
		free(copy);
	}
	json_object_foreach((json_t*)v, k, item) n += search_value(k, item, text, out, shown);
	json_array_foreach(v, i, item) n += search_value(key, item, text, out, shown);

	return n;
}

static int run_search(const calls_t *cs, const json_t *args, const char *logfile, buf_t *out) {
	const char *text = str(args, "text"), *file = str(args, "path"), *tool = str(args, "tool");
	long long limit = number(args, "limit", MAX_FOUND), found = 0;

	if (!*text) {
		buf_printf(out, "text is empty; list_files shows all files");
		return 0;
	}
	for (size_t i = cs->n; i-- > 0; ) {
		const call_t *c = cs->list[i];
		buf_t lines = { 0 };
		int shown = 0;
		if (is_ours(c) || (*tool && strcasecmp(tool, c->name))) continue;
		if (*file && !strstr(call_file(c), file) && !strstr(call_arg(c, "command"), file)) continue;
		search_value("input", c->input, text, &lines, &shown);
		if (c->result) {
			json_t *result = json_string(c->result);
			search_value("result", result, text, &lines, &shown);
			json_decref(result);
		}
		if (shown && ++found <= limit && out->len < MAX_TEXT) {
			buf_printf(out, "%s  %s  %s ", c->ref, c->time, c->name);
			add_line(out, call_file(c), strlen(call_file(c)));
			buf_printf(out, " (%s)\n%s", call_status(c), lines.data);
			if (shown > MAX_LINES) buf_printf(out, "  %d more lines\n", shown - MAX_LINES);
		} else if (shown) limit = found - 1 < limit?found - 1:limit;
		buf_free(&lines);
	}
	if (found > limit) buf_printf(out, "%lld older calls match too, search for more precise text "
			"or give path or tool\n", found - limit);
	if (!found) buf_printf(out, "not found in %zu calls in %d logs of %s\n", cs->n, cs->logs, cs->cwd);

	return 1;
}

/* show_call */

static const call_t *find_call(const calls_t *cs, const char *ref, buf_t *out) {
	for (size_t i = 0; i < cs->n; i++) if (!strcmp(cs->list[i]->ref, ref)) return cs->list[i];
	buf_printf(out, "there is no call %s, search_calls and list_files give the names", ref);

	return NULL;
}

static int run_show(const calls_t *cs, const json_t *args, const char *logfile, buf_t *out) {
	const call_t *c = find_call(cs, str(args, "call"), out);
	size_t offset = number(args, "offset", 0), end;
	buf_t b = { 0 };
	const char *key;
	json_t *v;

	if (!c) return 0;
	buf_printf(&b, "%s at %s, %s\n", c->name, c->time, call_status(c));
	if (json_is_string(c->input)) buf_printf(&b, "--- input (not complete)\n%s\n", json_string_value(c->input));
	json_object_foreach(c->input, key, v) {
		char *dump = json_is_string(v)?NULL:json_dumps(v, JSON_ENCODE_ANY|JSON_INDENT(2));
		buf_printf(&b, "--- %s\n%s\n", key, dump?dump:json_is_string(v)?json_string_value(v):"");
		free(dump);
	}
	buf_printf(&b, "--- result\n%s\n", c->result?c->result:"(none)");
	if (offset > b.len) offset = b.len;
	while (offset && (b.data[offset] & 0xc0) == 0x80) offset--;
	end = b.len - offset > MAX_TEXT?offset + MAX_TEXT:b.len;
	while (end < b.len && (b.data[end] & 0xc0) == 0x80) end--;
	buf_add(out, b.data + offset, end - offset);
	if (end < b.len) buf_printf(out, "\n[%zu of %zu bytes, go on with offset %zu]", end, b.len, end);
	buf_free(&b);

	return 1;
}

/* recover_file */

typedef struct state_s {
	char *text;		// NULL if we do not know it
	const call_t *from;	// that gave text, or changed it
	int unsure;
} state_t;

static void set_state(state_t *s, char *text, const call_t *c) {
	free(s->text);
	s->text = text;
	s->from = c;
}

/* returns 0 if the edit does not fit */
static int edit(state_t *s, const char *old, const char *new, int all, const call_t *c) {
	const char *at = s->text, *hit;
	buf_t b = { 0 };

	if (!*old) {
		// this makes a new file
		if (*s->text) return 0;
		set_state(s, estrdup(new), c);
		return 1;
	}
	if (!strstr(at, old)) return 0;
	while ((hit = strstr(at, old))) {
		buf_add(&b, at, hit - at);
		buf_add(&b, new, strlen(new));
		at = hit + strlen(old);
		if (!all) break;
	}
	buf_add(&b, at, strlen(at));
	set_state(s, b.data, c);

	return 1;
}

/* "1\ttext\n2\ttext", returns NULL if it is not that, or not from line 1 */
static char *read_text(const char *s) {
	buf_t b = { 0 };
	long n = 1;

	buf_add(&b, "", 0);
	while (*s) {
		char *end;
		size_t len = strcspn(s, "\n");
		// an empty line and a remark can follow
		if (!isdigit((unsigned char)*s) || strtol(s, &end, 10) != n || *end != '\t') break;
		if (n++ > 1) buf_add(&b, "\n", 1);
		buf_add(&b, end + 1, s + len - end - 1);
		s += len;
		if (*s) s++;
	}
	if (n == 1) buf_free(&b);

	return b.data;
}

static void apply(state_t *s, const call_t *c, buf_t *notes) {
	int fits = 1;

	if (!strcmp(c->name, "Write")) {
		set_state(s, estrdup(call_arg(c, "content")), c);
		s->unsure = 0;
	} else if (!strcmp(c->name, "Read")) {
		char *text;
		if (c->partial || number(c->input, "offset", 0) > 1 || json_object_get(c->input, "limit") ||
				!c->result || !(text = read_text(c->result))) return;
		// this also has the changes that were made in another way
		if (!s->text || strcmp(text, s->text)) set_state(s, text, c);
		else free(text);
		s->unsure = 0;
		return;
	} else if (!strcmp(c->name, "Edit")) {
		if (!s->text && !*call_arg(c, "old_string")) s->text = estrdup("");
		fits = s->text && edit(s, call_arg(c, "old_string"), call_arg(c, "new_string"),
				json_is_true(json_object_get(c->input, "replace_all")), c);
	} else if (!strcmp(c->name, "MultiEdit")) {
		json_t *e;
		size_t i;
		json_array_foreach(json_object_get(c->input, "edits"), i, e)
			fits = s->text && edit(s, str(e, "old_string"), str(e, "new_string"),
					json_is_true(json_object_get(e, "replace_all")), c) && fits;
	} else fits = 0;
	if (!fits) {
		s->unsure = 1;
		buf_printf(notes, "- %s %s could not be applied, %s\n", c->name, c->ref, s->text?
				"the file was changed in another way before it":
				"the log does not have the file from before it");
	} else if (c->status == CALL_UNKNOWN)
		buf_printf(notes, "- %s %s is applied, but the log does not tell if it was really done\n",
				c->name, c->ref);
}

/* a new file next to the logs, the agent does the rest: then it needs the
 * permission of the user, as for any other change */
static char *save(const char *logfile, const char *file, const char *text, buf_t *out) {
	const char *slash = strrchr(logfile, '/'), *base = strrchr(file, '/');
	char *dir = easprintf("%.*s/recovered", slash?(int)(slash - logfile):1, slash?logfile:".");
	char *path = NULL, *sub = easprintf("%s/XXXXXX", dir);
	size_t len = strlen(text), done = 0;
	int fd = -1;
	ssize_t n;

	// a directory for each, so the file keeps its name
	if ((!mkdir(dir, 0700) || errno == EEXIST) && mkdtemp(sub)) {
		path = easprintf("%s/%s", sub, base?base + 1:file);
		fd = open(path, O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC, 0600);
	}
	while (fd >= 0 && done < len && (n = write(fd, text + done, len - done)) > 0) done += n;
	if (fd < 0 || done < len || close(fd)) {
		buf_printf(out, "could not save it in %s: %s", dir, strerror(errno));
		free(path);
		path = NULL;
	}
	free(dir);
	free(sub);

	return path;
}

static int run_recover(const calls_t *cs, const json_t *args, const char *logfile, buf_t *out) {
	const char *path = str(args, "path"), *until = str(args, "after_call"), *file = NULL;
	const call_t **steps = ecalloc(cs->n + 1, sizeof(*steps)), *stop = NULL;
	size_t n = 0, lines = 0, i;
	state_t s = { 0 };
	buf_t notes = { 0 };
	char *saved = NULL;
	int several = 0, ok = 0;

	if (*until && !(stop = find_call(cs, until, out))) goto out;
	for (i = 0; i < cs->n; i++) {
		const call_t *c = cs->list[i];
		if (!is_change(c) && strcmp(c->name, "Read")) continue;
		if (!is_file(call_file(c), path)) continue;
		if (file && strcmp(file, call_file(c)) && !several++)
			buf_printf(out, "more than one file has this name, give the whole path:\n%s\n", file);
		if (several && strcmp(file, call_file(c))) {
			char *line = easprintf("%s\n", call_file(c));
			if (!strstr(out->data, line)) buf_add(out, line, strlen(line));
			free(line);
		}
		file = file?file:call_file(c);
		if (c->status != CALL_FAILED && c->status != CALL_CUT) steps[n++] = c;
	}
	if (several) goto out;
	if (!n) {
		buf_printf(out, "%s was never written, edited or read with a tool in %d logs of %s. "
				"If a command made it, search_calls can find that command.",
				path, cs->logs, cs->cwd);
		goto out;
	}
	for (i = 0; i < n; i++) {
		apply(&s, steps[i], &notes);
		if (steps[i] == stop) break;
	}
	if (stop && i == n) {
		buf_printf(out, "%s is not a call that wrote, edited or read %s", until, file);
		goto out;
	}
	if (!s.text) {
		buf_printf(out, "there was never enough of %s in the log to put it together. "
				"These calls have parts of it, see show_call:\n", file);
	} else {
		if (!(saved = save(logfile, file, s.text, out))) goto out;
		for (const char *t = s.text; *t; t++) lines += *t == '\n' || !t[1];
		buf_printf(out, "%s\nis %s as it was after %s %s at %s, %zu lines, %zu bytes.\n%s", saved, file,
				s.from->name, s.from->ref, s.from->time, lines, strlen(s.text),
				s.unsure?"NOT CERTAIN, see the remarks.\n":"");
		buf_printf(out, "Changes by commands or by the user after that are not in it. %s\n",
				exists(cs, file)?"The file exists: compare them (diff) before you replace it.":
				"The file is not there now: copy this one to put it back.");
		ok = 1;
	}
	if (notes.len) buf_printf(out, "Remarks:\n%s", notes.data);
	buf_printf(out, "All steps (after_call gives the file as it was after one of them):\n");
	if (n > MAX_STEPS) buf_printf(out, "  %zu earlier ones\n", n - MAX_STEPS);
	for (i = n > MAX_STEPS?n - MAX_STEPS:0; i < n; i++)
		buf_printf(out, "  %s  %s  %s\n", steps[i]->ref, steps[i]->time, steps[i]->name);
out:
	free(steps);
	free(saved);
	free(s.text);
	buf_free(&notes);

	return ok;
}

static const mcp_tool_t tools[] = {
	{ "list_files", "List the files that you wrote, edited or read in this directory, in all "
		"sessions, with those that are not there now marked.",
		"deleted lost files history of the agent",
		{ { "path", "string", "only paths with this text in it", 0 },
		{ "only_missing", "boolean", "only files that do not exist now", 0 } }, run_files },
	{ "search_calls", "Search the input and the results of all tools that you called in this "
		"directory, in all sessions, for example to find a lost edit or a command that made or "
		"deleted a file. Gives the last ones first.",
		"search logs earlier sessions lost edit deleted code",
		{ { "text", "string", "the text to find, on one line, upper and lower case are the same", 1 },
		{ "path", "string", "only calls for files, or commands, with this text in it", 0 },
		{ "tool", "string", "only this tool, like Edit or Bash", 0 },
		{ "limit", "integer", "how many calls to show (default 20)", 0 } }, run_search },
	{ "show_call", "Show everything of one call: its input and its result.",
		"show logged edit write command",
		{ { "call", "string", "as given by the other tools", 1 },
		{ "offset", "integer", "byte to start at, if it was too long", 0 } }, run_show },
	{ "recover_file", "Put a file together from the log as it was, also if it is deleted now. It is "
		"saved in a new place, the file itself is not touched.",
		"recover restore undelete lost deleted overwritten file older version",
		{ { "path", "string", "the file, the whole path or the end of it", 1 },
		{ "after_call", "string", "give the file as it was after this call (default: the last one)",
			0 } }, run_recover },
};

#define N_TOOLS	(sizeof(tools)/sizeof(tools[0]))

static json_t *list_tools(void) {
	json_t *list = json_array();

	for (size_t i = 0; i < N_TOOLS; i++) {
		const mcp_tool_t *t = &tools[i];
		json_t *props = json_object(), *needed = json_array();
		for (const arg_t *a = t->args; a->name; a++) {
			json_object_set_new(props, a->name, json_pack("{ss,ss}", "type", a->type,
						"description", a->text));
			if (a->needed) json_array_append_new(needed, json_string(a->name));
		}
		json_array_append_new(list, json_pack("{ss,ss,s{ss,so,so},s{sb,sb},s{ss}}",
				"name", t->name, "description", t->text, "inputSchema", "type", "object",
				"properties", props, "required", needed, "annotations", "readOnlyHint",
				strcmp(t->name, "recover_file") != 0, "destructiveHint", 0,
				"_meta", "anthropic/searchHint", t->hint));
	}

	return list;
}

static json_t *call_tool(const json_t *params, const char *logfile) {
	const mcp_tool_t *t = NULL;
	calls_t calls;
	buf_t out = { 0 };
	json_t *ret;
	int ok = 0;

	for (size_t i = 0; i < N_TOOLS; i++) if (!strcmp(tools[i].name, str(params, "name"))) t = &tools[i];
	buf_add(&out, "", 0);
	if (!t) buf_printf(&out, "there is no tool %s", str(params, "name"));
	else {
		calls_load(&calls, logfile);
		if (!calls.cwd) buf_printf(&out, "cannot read the log %s", logfile);
		else ok = t->run(&calls, json_object_get(params, "arguments"), logfile, &out);
		calls_free(&calls);
	}
	ret = json_pack("{s[{ss,ss%}],sb}", "content", "type", "text", "text", out.data, out.len,
			"isError", !ok);
	buf_free(&out);

	return ret?ret:json_pack("{s[{ss,ss}],sb}", "content", "type", "text", "text",
			"this text cannot be shown", "isError", 1);
}

char *mcp_config(const char *logfile) {
	char *self = realpath("/proc/self/exe", NULL), *log = realpath(logfile, NULL), *s;
	json_t *j;

	if (!self || !log) FATAL_errno("finding noetty or its log");
	j = json_pack("{s{s{ss,s[ss]}}}", "mcpServers", "noetty", "command", self,
			"args", "--mcp", log);
	if (!j || !(s = json_dumps(j, JSON_COMPACT))) FATAL("not enough memory, or a strange path: %s", log);
	json_decref(j);
	free(self);
	free(log);

	return s;
}

int mcp_serve(const char *logfile) {
	char *line = NULL;
	size_t size = 0;
	ssize_t len;

	while ((len = getline(&line, &size, stdin)) > 0) {
		json_t *msg = json_loadb(line, len, 0, NULL), *id = json_object_get(msg, "id"), *result = NULL;
		const char *method = str(msg, "method");

		if (!strcmp(method, "initialize")) {
			const char *version = str(json_object_get(msg, "params"), "protocolVersion");
			result = json_pack("{ss,s{s{}},s{ss,ss},ss}", "protocolVersion",
					*version?version:"2025-06-18", "capabilities", "tools",
					"serverInfo", "name", "noetty", "version", "1",
					"instructions", instructions);
		} else if (!strcmp(method, "tools/list")) result = json_pack("{so}", "tools", list_tools());
		else if (!strcmp(method, "tools/call"))
			result = call_tool(json_object_get(msg, "params"), logfile);
		else if (!strcmp(method, "ping")) result = json_object();
		// a notification has no id and gets no answer
		if (id && *method) {
			json_t *answer = result?json_pack("{ss,sO,sO}", "jsonrpc", "2.0", "id", id,
					"result", result):json_pack("{ss,sO,s{si,ss}}", "jsonrpc", "2.0",
					"id", id, "error", "code", -32601, "message", "not supported");
			json_dumpf(answer, stdout, JSON_COMPACT);
			putchar('\n');
			fflush(stdout);
			json_decref(answer);
		}
		json_decref(result);
		json_decref(msg);
	}
	free(line);

	return 0;
}
