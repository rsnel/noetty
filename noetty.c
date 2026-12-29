/* noetty.c - a small terminal front end for noeta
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
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <jansson.h>
#include "verbose.h"
#include "args.h"
#include "buf.h"
#include "images.h"
#include "mcp.h"
#include "md.h"
#include "proxy.h"
#include "sessions.h"
#include "sse.h"
#include "ui.h"

/* steer.py */
extern const char steer_py[];
extern const size_t steer_py_len;

#define PROMPT		"> "
#define ASK_PROMPT	"allow? [y]es, [a]lways, [n]o, or say what to do instead: "
#define ANSWER_PROMPT	"answer (number or text): "

#define RESULT_LINES	10	// of the output of a tool, the log has all of it
#define INPUT_LINES	20	// of each argument of a tool
#define TITLE_WIDTH	60	// of a command, if we have to tell which one it is
#define MAX_OUTPUT	(4<<20)	// bytes to remember of a command that is running
#define ASK_GUARD	0.4	// seconds, a quicker answer was meant for something else
#define ASK_SILENCE	1.0	// seconds without typing, before a question takes the prompt
#define NET_TIME	0.5	// seconds between two measurements of the speed
#define STALL_TIME	5	// seconds without a byte, in the middle of a reply
#define COST_TIME	5.0	// seconds between asking what it costs
#define QUIT_TIME	10	// seconds that noeta gets to stop by itself

/* kinds of output, with an empty line between them */
typedef enum section_e { NO_SECTION, THINKING, TOOLS, ANSWER } section_t;

/* a question from noeta that waits for the user */
typedef struct ask_s {
	struct ask_s *next;
	json_t *msg;		// the control_request
	size_t question;	// index, for AskUserQuestion
	json_t *answers;
	int printed;
} ask_t;

/* a tool that is running */
typedef struct tool_s {
	struct tool_s *next;
	char *id, *name, *title;
	double since;
	buf_t output;		// until now, pos is where we stopped printing
	int missing;		// output is not everything
} tool_t;

/* a call that is, or was, shown while the model writes it */
typedef struct live_s {
	struct live_s *next;
	char *name;
	long long index;
	buf_t args;		// until now
	int ended, complete;
} live_t;

/* a prompt that the model did not read yet */
typedef struct waiting_s {
	struct waiting_s *next;
	char *text, uuid[40];
} waiting_t;

static struct {
	pid_t pid;
	int in, out, err;
	buf_t to, from, errs;
	size_t scanned;
} engine = { .in = -1, .out = -1, .err = -1 };

static struct {
	int busy, interrupted, quitting, killed;
	int not_ours;		// noeta did not start the way we asked
	int streamed;		// text of this reply was printed while it arrived
	section_t section;	// of the last output
	int asking;		// the prompt is for the first ask
	int replaying;		// the history of a continued session arrives
	double replay_at;	// time of the last old prompt
	int full;		// show everything of a tool, while it happens
	live_t *live;		// of this reply, the last one first
	char *last_call;	// the id of the call that was printed last
	json_t *last_input;	// what we printed of that call, if it was everything
	int steer;		// noeta tells us when a prompt is read (steer.py)
	double busy_since, quit_since, ask_since, key_since, cost_since;
	long long context, window;	// tokens
	double cost;
	unsigned long requests;	// proxy_requests() at the start of this turn
	unsigned long nrequest;	// for the ids of our control requests
	int log_warned;
	char *session, *mode, *model, *new_model, *cwd;
	waiting_t *waiting;
	tool_t *tools;
	int net_active;		// requests
	double net_since, in, out;	// kB/s
	ask_t *asks;
} st;

static int sigpipe[2];

/* the commands that do not go to noeta */
static const char *own[] = { "/help", "/quit", "/exit", "/mode", "/model",
	"/context", "/cost", "/log", "/raw", "/full", "/image" };

static double now(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

static void on_signal(int sig) {
	int saved = errno;
	char c = sig;

	if (write(sigpipe[1], &c, 1) < 0) {} // full: then there is enough to do
	errno = saved;
}

static void set_str(char **dst, const char *src) {
	if (!src) return;
	free(*dst);
	*dst = estrdup(src);
}

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

static int is(const json_t *o, const char *key, const char *value) {
	return !strcmp(str(o, key), value);
}

/* talking to noeta */

// takes ownership of j
static void engine_send(json_t *j) {
	char *s;

	if (!j) FATAL("not enough memory for a message to noeta");
	if (!(s = json_dumps(j, JSON_COMPACT))) FATAL("not enough memory for a message to noeta");
	json_decref(j);
	buf_add(&engine.to, s, strlen(s));
	buf_add(&engine.to, "\n", 1);
	free(s);
}

/* why comes back in the answer: 'u' the user wants to know, 's' for the
 * status line, 'm' the model changed; takes ownership of request */
static void send_control(char why, json_t *request) {
	char id[32];

	snprintf(id, sizeof(id), "%c-%lu", why, ++st.nrequest);
	engine_send(json_pack("{ss,ss,so}", "type", "control_request",
				"request_id", id, "request", request));
}

static void ask_context(char why) {
	send_control(why, json_pack("{ss}", "subtype", "get_context_usage"));
}

static void ask_cost(char why) {
	if (why == 's') {
		// noeta reads its whole log for this
		if (now() - st.cost_since < COST_TIME) return;
		st.cost_since = now();
	}
	send_control(why, json_pack("{ss}", "subtype", "get_session_cost"));
}

/* tools on this computer */

/* the argument that tells the most, on one line */
static char *call_title(const json_t *input) {
	static const char *keys[] = { "command", "file_path", "path", "pattern", "description", NULL };

	for (const char **k = keys; *k; k++)
		if (*str(input, *k)) return ui_one_line(str(input, *k), TITLE_WIDTH);

	return estrdup("");
}

static void tool_start(const char *id, const char *name, const json_t *input) {
	tool_t *t = ecalloc(1, sizeof(*t)), **tp;

	t->id = estrdup(id);
	t->name = estrdup(name);
	t->title = call_title(input);
	t->since = now();
	for (tp = &st.tools; *tp; tp = &(*tp)->next);
	*tp = t;
}

/* NULL means all of them */
static void tool_stop(const char *id) {
	tool_t *t, **tp = &st.tools;

	while ((t = *tp)) {
		if (id && strcmp(t->id, id)) {
			tp = &t->next;
			continue;
		}
		*tp = t->next;
		free(t->id);
		free(t->name);
		free(t->title);
		buf_free(&t->output);
		free(t);
	}
}

static tool_t *tool_find(const char *id) {
	tool_t *t = st.tools;

	while (t && strcmp(t->id, id)) t = t->next;

	return t;
}

/* waiting for permission is not running */
static void tool_restart(const char *id) {
	tool_t *t = tool_find(id);

	if (t) t->since = now();
}

static void set_busy(int busy) {
	if (busy && !st.busy) {
		st.busy_since = now();
		st.requests = proxy_requests();
	}
	st.busy = busy;
	st.interrupted = 0;
}

static void interrupt(void) {
	if (st.interrupted) return;
	st.interrupted = 1;
	send_control('s', json_pack("{ss}", "subtype", "interrupt"));
}

static void quit(void) {
	if (st.quitting) return;
	if (st.busy) interrupt();
	st.quitting = 1;
	st.quit_since = now();
}

static void engine_start(char **argv) {
	int in[2], out[2], err[2];

	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC))
		FATAL_errno("pipe2()");
	if ((engine.pid = fork()) < 0) FATAL_errno("fork()");
	if (!engine.pid) {
		// a session of its own, ctrl-c is for us
		setsid();
		signal(SIGPIPE, SIG_DFL);
		if (dup2(in[0], 0) < 0 || dup2(out[1], 1) < 0 || dup2(err[1], 2) < 0) _exit(127);
		execvp(argv[0], argv);
		fprintf(stderr, "cannot start %s: %s (is noeta installed? see -n)\n",
				argv[0], strerror(errno));
		_exit(127);
	}
	close(in[0]);
	close(out[1]);
	close(err[1]);
	engine.in = in[1];
	engine.out = out[0];
	engine.err = err[0];
	// noeta may be busy writing to us, waiting for each other is no good
	fcntl(engine.in, F_SETFL, O_NONBLOCK);
}

/* the arguments of a tool, while the model writes them */

static void live_free(void) {
	while (st.live) {
		live_t *l = st.live;
		st.live = l->next;
		free(l->name);
		buf_free(&l->args);
		free(l);
	}
}

/* the last one can still be busy */
static void live_end(void) {
	if (!st.live || st.live->ended || !st.live->args.len) return;
	st.live->ended = 1;
	st.live->complete = args_end();
}

/* prompts of the user */

static void show_waiting(void) {
	size_t n = 0, i = 0;
	char **lines;

	for (waiting_t *w = st.waiting; w; w = w->next) n++;
	lines = ecalloc(n + 1, sizeof(*lines));
	for (waiting_t *w = st.waiting; w; w = w->next) lines[i++] = easprintf("waiting: %s", w->text);
	ui_set_waiting(lines, n);
}

static void show_prompt_text(const char *text) {
	st.section = NO_SECTION;
	ui_empty_line();
	ui_printf(BOLD, "> %s\n", text);
	ui_empty_line();
}

/* the model reads the prompt with this uuid, NULL means the first one */
static void prompt_taken(const char *uuid) {
	waiting_t *w, **wp;

	for (wp = &st.waiting; (w = *wp); wp = &w->next) if (!uuid || !strcmp(w->uuid, uuid)) break;
	if (!w) return;
	*wp = w->next;
	live_end();
	live_free();
	show_prompt_text(w->text);
	st.streamed = 0;	// an interrupted reply does not come back
	free(w->text);
	free(w);
	show_waiting();
	if (!st.busy) set_busy(1);
}

static void send_prompt(const char *text) {
	json_t *j = json_string(text), *list;
	waiting_t *w, **wp;

	if (!j) {
		ui_printf(RED, "this is not valid UTF-8, not sent\n");
		return;
	}
	list = json_pack("[{ss,sO}]", "type", "text", "text", j);
	if (*text != '/') images_add_blocks(list, text);
	if (json_array_size(list) > 1) {
		json_decref(j);
		j = list;
	} else json_decref(list);
	w = ecalloc(1, sizeof(*w));
	w->text = estrdup(text);
	snprintf(w->uuid, sizeof(w->uuid), "noetty-%d-%lu", (int)getpid(), ++st.nrequest);
	for (wp = &st.waiting; *wp; wp = &(*wp)->next);
	*wp = w;
	engine_send(json_pack("{ss,ss,s{ss,so}}", "type", "user", "uuid", w->uuid,
				"message", "role", "user", "content", j));
	if (st.busy || !st.session || st.replaying) show_waiting();
	else prompt_taken(NULL);
}

/* the model cannot see the images of this prompt, the plugin did not send it */
static void on_refused(const json_t *msg) {
	waiting_t *w, **wp;

	for (wp = &st.waiting; (w = *wp); wp = &w->next) if (!strcmp(w->uuid, str(msg, "prompt"))) break;
	if (w) {
		*wp = w->next;
		show_prompt_text(w->text);
		free(w->text);
		free(w);
		show_waiting();
	}
	ui_newline();
	ui_printf(RED, "not sent: according to noeta %s cannot see images. Choose another model with "
			"/model, then get the prompt back with the up arrow.\n", str(msg, "model"));
	if (!json_is_true(json_object_get(msg, "busy")) && st.busy) set_busy(0);
}

/* ctrl-v (NULL), or a pasted text */
static char *on_paste(const char *text) {
	int n;

	if (st.asking) return NULL;
	if (text) return images_dropped(text);

	return (n = images_add_clipboard())?easprintf("[Image #%d] ", n):NULL;
}

/* showing what happens */

/* print at most max lines (0: everything), with an indent */
static void print_block(style_t style, const char *s, int max, const char *indent) {
	int n = 0;

	ui_newline();
	while (*s) {
		size_t len = strcspn(s, "\n");
		if (max && n == max) {
			int more = 1;
			while ((s = strchr(s, '\n')) && *++s) more++;
			ui_printf(DIM, "%s... %d more line%s\n", indent, more, more == 1?"":"s");
			return;
		}
		ui_printf(style, "%s%.*s\n", indent, (int)len, s);
		s += len;
		if (*s) s++;
		n++;
	}
}

static void print_input(const json_t *input, int max) {
	const char *key;
	json_t *v;

	json_object_foreach((json_t*)input, key, v) {
		char *dump = json_is_string(v)?NULL:json_dumps(v, JSON_ENCODE_ANY|JSON_INDENT(2));
		const char *s = dump?dump:json_string_value(v);
		style_t style = args_style(key);
		if (!s) s = "";
		if (strchr(s, '\n')) {
			ui_printf(DIM, "  %s:\n", key);
			print_block(style, s, max, "    ");
		} else {
			ui_printf(DIM, "  %s: ", key);
			ui_printf(style, "%s\n", s);
		}
		free(dump);
	}
}

static void begin_section(section_t section) {
	if (section == st.section) return;
	md_end();
	ui_empty_line();
	st.section = section;
}

/* something of this call is printed now, input is what we show of it */
static void set_last_call(const char *id, json_t *input) {
	set_str(&st.last_call, id);
	json_decref(st.last_input);
	st.last_input = json_incref(input);
}

/* before the output of a tool: tell which one it is, if that is not clear */
static void begin_output(const char *id, const tool_t *t) {
	begin_section(TOOLS);
	ui_newline();
	if (!st.full || !t || (st.last_call && !strcmp(st.last_call, id))) return;
	ui_printf(CYAN, "* %s ", t->name);
	ui_printf(PLAIN, "%s\n", t->title);
	set_last_call(id, NULL);
}

/* What is left to print of a result, if a part of it was shown before, or NULL
 * if it is something else than what we have shown */
static const char *rest_of_result(const tool_t *t, const char *s) {
	const char *shown = t->output.data;
	size_t len = t->output.pos;

	while (len && *shown == '\n') {
		shown++;
		len--;
	}
	while (len && shown[len-1] == '\n') len--;
	s += strspn(s, "\n");
	if (t->missing || strncmp(s, shown, len) || (s[len] && s[len] != '\n')) return NULL;
	s += len;

	return *s?s + 1:s;
}

static void print_text_result(style_t style, const char *s, const tool_t *t) {
	const char *rest;

	if (t && t->output.pos) {
		if ((rest = rest_of_result(t, s))) s = rest;
		else ui_printf(DIM, "  this is what the model gets:\n");
	}
	print_block(style, s, st.full && !st.replaying?0:RESULT_LINES, "  | ");
}

static void print_tool_result(const json_t *block) {
	json_t *content = json_object_get(block, "content"), *b;
	style_t style = json_is_true(json_object_get(block, "is_error"))?RED:DIM;
	tool_t *t = tool_find(str(block, "tool_use_id"));
	size_t i;

	begin_output(str(block, "tool_use_id"), t);
	if (json_is_string(content)) {
		print_text_result(style, json_string_value(content), t);
		return;
	}
	json_array_foreach(content, i, b) {
		if (is(b, "type", "text")) print_text_result(style, str(b, "text"), i?NULL:t);
		else ui_printf(DIM, "  | (%s)\n", str(b, "type"));
	}
}

/* new output of a command that is still running */
static void on_output(const json_t *msg) {
	tool_t *t = tool_find(str(msg, "call"));
	const char *s = str(msg, "text"), *end;

	// if it is not shown from the start, the result has everything
	if (!t || !st.full || t->output.len > MAX_OUTPUT) {
		if (t) t->missing = 1;
		return;
	}
	if (json_is_true(json_object_get(msg, "missing"))) {
		if (t->output.pos < t->output.len) buf_add(&t->output, "\n", 1);
		buf_printf(&t->output, "(some output is not shown)\n");
		t->missing = 1;
	}
	buf_add(&t->output, s, strlen(s));
	// complete lines only, there can be more than one command
	s = t->output.data + t->output.pos;
	if (!(end = memrchr(s, '\n', t->output.len - t->output.pos))) return;
	begin_output(t->id, t);
	args_indented(DIM, "  | ", s, end + 1 - s);
	t->output.pos += end + 1 - s;
}

/* thinking or an answer, or a part of it */
static void print_reply(section_t section, const char *text) {
	// models like to start with newlines, or send nothing else
	if (section != st.section) text += strspn(text, "\r\n");
	if (!*text) return;
	begin_section(section);
	if (section == THINKING) ui_text(DIM, text, strlen(text));
	else md_text(text, strlen(text));
}

/* Was this call shown completely? The id can be another one now, noeta changes
 * it if the model used it before */
static int live_shown(const char *name, const json_t *input) {
	int ret = 0;

	for (live_t *l = st.live; l && !ret; l = l->next) {
		json_t *shown;
		if (strcmp(l->name, name)) continue;
		if (!l->args.len) ret = !json_object_size(input);
		if (!l->complete) continue;
		shown = json_loadb(l->args.data, l->args.len, JSON_ALLOW_NUL, NULL);
		ret = json_equal(shown, input);
		json_decref(shown);
	}

	return ret;
}

static void on_args(const json_t *msg) {
	long long index = json_integer_value(json_object_get(msg, "index"));
	const char *text = str(msg, "text");
	live_t *l;

	if (!st.busy) set_busy(1);
	if (!st.full) return;
	for (l = st.live; l && l->index != index; l = l->next);
	if (!l) {
		// it started before /full, or has no name yet
		if (!*str(msg, "name")) return;
		live_end();
		l = ecalloc(1, sizeof(*l));
		l->name = estrdup(str(msg, "name"));
		l->index = index;
		l->next = st.live;
		st.live = l;
		// this one is a question, that is shown in its own way
		if (is(msg, "name", "AskUserQuestion")) return;
		begin_section(TOOLS);
		ui_newline();
		ui_printf(CYAN, "* %s\n", str(msg, "name"));
		set_last_call("", NULL);
		args_start();
	}
	// two at the same time would be a mess, then the first is shown when it is ready
	if (l != st.live || l->ended || !*text || is(msg, "name", "AskUserQuestion")) return;
	buf_add(&l->args, text, strlen(text));
	args_text(text, strlen(text));
}

/* noeta asks the same again */
static void on_cut(void) {
	if (!st.live && !st.streamed) return;
	live_end();
	live_free();
	md_end();
	ui_newline();
	ui_printf(DIM, "(the reply was cut short, trying again)\n");
	st.streamed = 0;
}

static void on_stream_event(const json_t *ev) {
	const char *type = str(ev, "type");
	json_t *delta = json_object_get(ev, "delta");

	if (!strcmp(type, "message_start")) {
		// work can start without a prompt, if a background task is ready
		if (!st.busy) set_busy(1);
		md_end();
		if (st.streamed) {
			ui_newline();
			ui_printf(DIM, "(the reply was cut short, trying again)\n");
		}
		st.streamed = 0;
	} else if (!strcmp(type, "content_block_delta")) {
		const char *text = str(delta, "text"), *thinking = str(delta, "thinking");
		live_end();
		print_reply(THINKING, thinking);
		print_reply(ANSWER, text);
		if (*text) st.streamed = 1;
	} else if (!strcmp(type, "content_block_stop")) {
		md_end();
		ui_newline();
	}
}

static void on_assistant(const json_t *message) {
	json_t *b, *usage, *last = NULL;
	int max = st.full && !st.replaying?0:INPUT_LINES;
	size_t i;

	live_end();
	md_end();
	ui_newline();
	json_array_foreach(json_object_get(message, "content"), i, b) {
		// normally it was printed while it arrived
		if (st.replaying && *str(b, "thinking")) {
			print_reply(THINKING, str(b, "thinking"));
			ui_newline();
		}
		if (is(b, "type", "text") && !st.streamed) {
			print_reply(ANSWER, str(b, "text"));
			md_end();
			ui_newline();
		} else if (is(b, "type", "tool_use")) {
			json_t *input = json_object_get(b, "input");
			if (!st.replaying) tool_start(str(b, "id"), str(b, "name"), input);
			if (!live_shown(str(b, "name"), input)) {
				begin_section(TOOLS);
				ui_newline();
				ui_printf(CYAN, "* %s\n", str(b, "name"));
				if (!is(b, "name", "AskUserQuestion")) print_input(input, max);
			}
			last = b;
		}
	}
	// then a question about it does not have to show it again
	if (last) set_last_call(str(last, "id"), max?NULL:json_object_get(last, "input"));
	live_free();
	st.streamed = 0;
	if (st.replaying) return;
	usage = json_object_get(message, "usage");
	st.context = json_integer_value(json_object_get(usage, "input_tokens")) +
		json_integer_value(json_object_get(usage, "cache_creation_input_tokens")) +
		json_integer_value(json_object_get(usage, "cache_read_input_tokens")) +
		json_integer_value(json_object_get(usage, "output_tokens"));
	ask_cost('s');
}

static void on_result(const json_t *msg) {
	json_t *usage = json_object_get(msg, "usage"), *e;
	long turns = json_integer_value(json_object_get(msg, "num_turns"));
	size_t i;

	live_end();
	live_free();
	md_end();
	ui_newline();
	json_array_foreach(json_object_get(msg, "errors"), i, e)
		ui_printf(RED, "%s\n", json_string_value(e)?json_string_value(e):"error");
	if (turns) {
		st.cost = json_number_value(json_object_get(msg, "total_cost_usd"));
		ui_printf(DIM, "-- %ld call%s, %lld in (%lld cached), %lld out, %.1f s\n",
				turns, turns == 1?"":"s",
				(long long)(json_integer_value(json_object_get(usage, "input_tokens")) +
				json_integer_value(json_object_get(usage, "cache_creation_input_tokens")) +
				json_integer_value(json_object_get(usage, "cache_read_input_tokens"))),
				(long long)json_integer_value(json_object_get(usage, "cache_read_input_tokens")),
				(long long)json_integer_value(json_object_get(usage, "output_tokens")),
				json_integer_value(json_object_get(msg, "duration_ms"))/1000.0);
		// a provider from config.toml has its own URL
		if (proxy_requests() == st.requests)
			ui_printf(RED, "warning: this did not pass through noetty, "
					"so it is NOT in the log\n");
	}
	st.streamed = 0;
	tool_stop(NULL);
	set_busy(0);
	// without steer.py noeta keeps a prompt until now
	if (!st.steer) prompt_taken(NULL);
}

static void on_init(const json_t *msg) {
	json_t *cmds = json_object_get(msg, "slash_commands"), *c;
	size_t n = sizeof(own)/sizeof(own[0]), i;
	char **words = ecalloc(n + json_array_size(cmds), sizeof(*words));

	for (i = 0; i < n; i++) words[i] = estrdup(own[i]);
	json_array_foreach(cmds, i, c)
		words[n++] = easprintf("/%s", json_string_value(c)?json_string_value(c):"");
	ui_set_commands(words, n);
	set_str(&st.session, str(msg, "session_id"));
	set_str(&st.mode, str(msg, "permissionMode"));
	set_str(&st.model, str(msg, "model"));
	set_str(&st.cwd, str(msg, "cwd"));
	st.steer = json_is_true(json_object_get(msg, "noetty_steer"));
	proxy_log_session(st.session, str(msg, "cwd"));
	st.replaying = json_is_true(json_object_get(msg, "noetty_replay"));
	ask_context('s');
	ask_cost('s');
	ui_printf(BOLD, "noetty");
	ui_printf(PLAIN, " (noeta %s) in %s\n", str(msg, "claude_code_version"), str(msg, "cwd"));
	ui_printf(PLAIN, "model %s at %s\n", st.model, proxy_origin());
	if (*str(msg, "noetty_old_model") && !is(msg, "noetty_old_model", st.model))
		ui_printf(RED, "this session used %s before\n", str(msg, "noetty_old_model"));
	if (!strcmp(st.mode, "bypassPermissions"))
		ui_printf(PLAIN, "permission mode bypassPermissions asks for almost nothing, see /mode\n");
	ui_printf(DIM, "log: %s\n/help for help\n", proxy_logfile());
	// typed before noeta was ready
	if (!st.steer) prompt_taken(NULL);
}

/* the history is complete, from here on everything is new */
static void on_replayed(void) {
	time_t t = st.replay_at;
	struct tm tm;
	char s[32];

	if (!st.replaying) return;
	st.replaying = 0;
	if (!t) return;
	localtime_r(&t, &tm);
	strftime(s, sizeof(s), "%Y-%m-%d %H:%M", &tm);
	ui_newline();
	ui_printf(DIM, "-- continued, the last prompt was at %s\n", s);
}

static void on_system(const json_t *msg) {
	const char *type = str(msg, "subtype");

	if (!strcmp(type, "init")) on_init(msg);
	else if (!strcmp(type, "status")) {
		// init has the mode of now
		if (*str(msg, "permissionMode") && !st.replaying) set_str(&st.mode, str(msg, "permissionMode"));
	} else if (!strcmp(type, "local_command_output") || !strcmp(type, "informational"))
		print_block(PLAIN, str(msg, "content"), 0, "");
	else if (!strcmp(type, "noetty_args")) on_args(msg);
	else if (!strcmp(type, "noetty_output")) on_output(msg);
	else if (!strcmp(type, "noetty_cut")) on_cut();
	else if (!strcmp(type, "noetty_refused")) on_refused(msg);
	else if (!strcmp(type, "noetty_taken")) prompt_taken(str(msg, "prompt"));
	else if (!strcmp(type, "noetty_prompt")) {
		show_prompt_text(str(msg, "content"));
		st.replay_at = json_number_value(json_object_get(msg, "at"));
	} else if (!strcmp(type, "noetty_replayed")) on_replayed();
	else if (!strcmp(type, "compact_boundary")) {
		if (!st.replaying) ask_context('s');
		ui_newline();
		ui_printf(DIM, "(the conversation was compacted)\n");
	} else if (!strcmp(type, "task_started")) {
		ui_newline();
		ui_printf(DIM, "(sub-agent %s started)\n", str(msg, "task_id"));
	} else if (!strcmp(type, "task_notification")) {
		ui_newline();
		ui_printf(DIM, "(sub-agent %s %s)\n", str(msg, "task_id"), str(msg, "status"));
	}
}

static void on_control_response(const json_t *r) {
	json_t *body = json_object_get(r, "response"), *c;
	const char *text = str(body, "text"), *dollar;
	char why = str(r, "request_id")[0];
	size_t i;

	if (is(r, "subtype", "error")) {
		if (why == 's') return;
		ui_newline();
		ui_printf(RED, "%s\n", str(r, "error"));
		return;
	}
	if (why == 'm') {
		set_str(&st.model, st.new_model);
		ask_context('s');
	}
	if ((dollar = strchr(text, '$'))) st.cost = strtod(dollar + 1, NULL);
	if (json_object_get(body, "totalTokens")) {
		st.context = json_integer_value(json_object_get(body, "totalTokens"));
		st.window = json_integer_value(json_object_get(body, "maxTokens"));
	}
	if (why != 'u') return;
	if (*text) print_block(PLAIN, text, 0, "");
	else if (json_object_get(body, "totalTokens")) {
		ui_newline();
		json_array_foreach(json_object_get(body, "categories"), i, c)
			ui_printf(PLAIN, "%8lld  %s\n",
					(long long)json_integer_value(json_object_get(c, "tokens")),
					str(c, "name"));
		ui_printf(BOLD, "%8lld  of %lld tokens\n", st.context, st.window);
	}
}

/* questions from noeta */

static json_t *ask_request(const ask_t *a) {
	return json_object_get(a->msg, "request");
}

static json_t *ask_questions(const ask_t *a) {
	if (!is(ask_request(a), "tool_name", "AskUserQuestion")) return NULL;
	return json_object_get(json_object_get(ask_request(a), "input"), "questions");
}

static void on_control_request(json_t *msg) {
	ask_t *a, **ap;

	if (!is(json_object_get(msg, "request"), "subtype", "can_use_tool")) {
		engine_send(json_pack("{ss,s{ss,ss,ss}}", "type", "control_response",
				"response", "subtype", "error", "request_id",
				str(msg, "request_id"), "error", "not supported by noetty"));
		return;
	}
	a = ecalloc(1, sizeof(*a));
	a->msg = json_incref(msg);
	a->answers = json_object();
	for (ap = &st.asks; *ap; ap = &(*ap)->next);
	*ap = a;
}

// takes ownership of response
static void ask_answer(json_t *response) {
	ask_t *a = st.asks;

	engine_send(json_pack("{ss,s{ss,ss,so}}", "type", "control_response",
			"response", "subtype", "success", "request_id",
			str(a->msg, "request_id"), "response", response));
	tool_restart(str(ask_request(a), "tool_use_id"));
	st.asks = a->next;
	st.asking = 0;
	json_decref(a->msg);
	json_decref(a->answers);
	free(a);
}

static void ask_deny(const char *message, int stop) {
	ask_answer(json_pack("{ss,ss,sb}", "behavior", "deny", "message", message,
				"interrupt", stop));
}

static void ask_print(ask_t *a) {
	json_t *r = ask_request(a), *q, *o;
	size_t i;

	ui_newline();
	if ((q = json_array_get(ask_questions(a), a->question))) {
		ui_printf(BOLD, "%s\n", str(q, "question"));
		json_array_foreach(json_object_get(q, "options"), i, o)
			ui_printf(PLAIN, "  %zu. %s%s%s\n", i + 1, str(o, "label"),
					*str(o, "description")?" - ":"", str(o, "description"));
		if (json_is_true(json_object_get(q, "multiSelect")))
			ui_printf(DIM, "  more than one is possible: 1,3\n");
	} else {
		// everything, nobody should approve what he can not see
		ui_printf(BOLD, "%s\n", *str(r, "title")?str(r, "title"):str(r, "tool_name"));
		if (st.last_input && !strcmp(st.last_call, str(r, "tool_use_id")) &&
				json_equal(st.last_input, json_object_get(r, "input")))
			ui_printf(DIM, "  (as shown above)\n");
		else print_input(json_object_get(r, "input"), 0);
		if (*str(r, "decision_reason")) ui_printf(PLAIN, "%s\n", str(r, "decision_reason"));
	}
	a->printed = 1;
}

/* "1,3" gives the labels of options 1 and 3, returns NULL if line is not
 * a list of numbers of options */
static char *pick_options(const json_t *options, const char *line) {
	buf_t b = { 0 };

	while (1) {
		char *end;
		unsigned long i;
		line += strspn(line, " ");
		if (!isdigit((unsigned char)*line)) break;
		i = strtoul(line, &end, 10);
		if (i < 1 || i > json_array_size(options)) break;
		buf_printf(&b, "%s%s", b.len?", ":"", str(json_array_get(options, i - 1), "label"));
		line = end + strspn(end, " ");
		if (!*line) return b.data;
		if (*line++ != ',') break;
	}
	buf_free(&b);

	return NULL;
}

static void ask_line(const char *line) {
	ask_t *a = st.asks;
	json_t *q = json_array_get(ask_questions(a), a->question), *input;

	if (now() - st.ask_since < ASK_GUARD || !line[strspn(line, " \t\n")]) {
		st.ask_since = now() - ASK_GUARD;
		return;
	}
	ui_newline();
	ui_printf(BOLD, "%s%s\n", q?ANSWER_PROMPT:"allow? ", line);
	if (q) {
		char *picked = pick_options(json_object_get(q, "options"), line);
		json_object_set_new(a->answers, str(q, "question"), json_string(picked?picked:line));
		free(picked);
		a->printed = 0;
		if (++a->question < json_array_size(ask_questions(a))) return;
		input = json_deep_copy(json_object_get(ask_request(a), "input"));
		json_object_set(input, "answers", a->answers);
		ask_answer(json_pack("{ss,so}", "behavior", "allow", "updatedInput", input));
	} else if (!strcasecmp(line, "y") || !strcasecmp(line, "yes")) {
		ask_answer(json_pack("{ss,sO}", "behavior", "allow", "updatedInput",
					json_object_get(ask_request(a), "input")));
	} else if (!strcasecmp(line, "a") || !strcasecmp(line, "always")) {
		ask_answer(json_pack("{ss,sO,s[{ss}]}", "behavior", "allow", "updatedInput",
					json_object_get(ask_request(a), "input"),
					"updatedPermissions", "type", "addRules"));
	} else if (!strcasecmp(line, "n") || !strcasecmp(line, "no")) ask_deny("", 0);
	else ask_deny(line, 0);
}

/* input of the user */

static void help(void) {
	ui_printf(PLAIN,
		"/mode MODE     default, acceptEdits, plan, auto or bypassPermissions\n"
		"/model MODEL   use another model\n"
		"/context       what fills the context window\n"
		"/cost          what this session cost\n"
		"/log           where the log is\n"
		"/raw           show the markdown of the model as it is, or not\n"
		"/full          show everything of a tool while it happens, or a summary\n"
		"/image [FILE]  put an image in the prompt, from the clipboard without FILE\n"
		"               (or ctrl-v, or drop the file on the terminal)\n"
		"/quit          or ctrl-d\n"
		"Other commands go to noeta, the tab key completes them (and filenames).\n"
		"You can send a prompt while the model is busy, it reads that when it is ready\n"
		"for its next step. ctrl-c interrupts the model, or clears what you typed.\n"
		"A pasted text can have more than one line, alt-enter does not send.\n");
}

/* the argument of a command, or NULL if line is another command */
static const char *command(const char *line, const char *name) {
	size_t len = strlen(name);

	if (strncmp(line, name, len) || (line[len] && line[len] != ' ')) return NULL;

	return line + len + strspn(line + len, " ");
}

static void user_line(const char *line) {
	const char *arg;

	if (!line[strspn(line, " \t\n")]) return;
	for (size_t i = 0; i < sizeof(own)/sizeof(own[0]); i++)
		if (command(line, own[i])) show_prompt_text(line);
	if (command(line, "/quit") || command(line, "/exit")) quit();
	else if (command(line, "/help")) help();
	else if (command(line, "/log")) ui_printf(PLAIN, "%s, %lu requests\n",
			proxy_logfile(), proxy_requests());
	else if (command(line, "/raw")) {
		md_raw = !md_raw;
		ui_printf(PLAIN, "markdown is shown %s\n", md_raw?"as it is":"with colors");
	} else if (command(line, "/full")) {
		st.full = !st.full;
		ui_printf(PLAIN, "tools are shown %s\n", st.full?"completely, while they work":
				"when they are ready, long texts are cut off");
	} else if ((arg = command(line, "/image"))) {
		int n = *arg?images_add_file(arg):images_add_clipboard();
		char *s = easprintf("[Image #%d] ", n);
		if (n) ui_insert(s);
		free(s);
	} else if (command(line, "/cost")) ask_cost('u');
	else if (command(line, "/context")) ask_context('u');
	else if ((arg = command(line, "/mode"))) {
		if (*arg) send_control('u', json_pack("{ss,ss}", "subtype",
					"set_permission_mode", "mode", arg));
		else ui_printf(PLAIN, "%s\n", st.mode?st.mode:"?");
	} else if ((arg = command(line, "/model"))) {
		if (*arg) {
			send_control('m', json_pack("{ss,ss}", "subtype", "set_model",
						"model", arg));
			set_str(&st.new_model, arg);
		} else ui_printf(PLAIN, "%s\n", st.model?st.model:"?");
	} else send_prompt(line);
}

static void on_line(char *line) {
	if (!line) quit();
	else if (st.asking) ask_line(line);
	else if (!st.quitting) {
		user_line(line);
	}
	free(line);
}

/* events */

static void on_message(const char *line, size_t len) {
	json_error_t err;
	json_t *msg = json_loadb(line, len, JSON_ALLOW_NUL, &err);

	if (!msg) {
		ui_newline();
		ui_printf(RED, "noeta: %.*s\n", (int)(len > 200?200:len), line);
		return;
	}
	if (is(msg, "type", "stream_event")) on_stream_event(json_object_get(msg, "event"));
	else if (is(msg, "type", "assistant")) on_assistant(json_object_get(msg, "message"));
	else if (is(msg, "type", "user")) {
		json_t *b;
		size_t i;
		json_array_foreach(json_object_get(json_object_get(msg, "message"), "content"), i, b)
			if (is(b, "type", "tool_result")) {
				print_tool_result(b);
				tool_stop(str(b, "tool_use_id"));
			}
	} else if (is(msg, "type", "result")) on_result(msg);
	else if (is(msg, "type", "system")) on_system(msg);
	else if (is(msg, "type", "control_request")) on_control_request(msg);
	else if (is(msg, "type", "control_response"))
		on_control_response(json_object_get(msg, "response"));
	json_decref(msg);
}

/* noeta -p only prints text. If it changes the mode of the terminal then it
 * shows its own user interface, that would be a mess here */
static int is_interface(const buf_t *b) {
	if (st.session || !memmem(b->data + b->pos, b->len - b->pos, "\033[?", 3)) return 0;
	st.not_ours = st.killed = 1;
	// it is the leader of its own process group
	kill(-engine.pid, SIGTERM);
	close(engine.out);
	close(engine.err);
	engine.out = engine.err = -1;

	return 1;
}

static void read_engine(void) {
	buf_t *b = &engine.from;
	char *nl;

	if (buf_read(b, engine.out) <= 0) {
		close(engine.out);
		engine.out = -1;
		return;
	}
	if (is_interface(b)) return;
	// a line can be large (images), do not search it over and over
	while ((nl = memchr(b->data + b->pos + engine.scanned, '\n',
					b->len - b->pos - engine.scanned))) {
		size_t len = nl - (b->data + b->pos);
		if (len) on_message(b->data + b->pos, len);
		buf_consume(b, len + 1);
		engine.scanned = 0;
		if (!b->data) return;
	}
	engine.scanned = b->len - b->pos;
}

static void read_errors(void) {
	buf_t *b = &engine.errs;
	char *nl;
	ssize_t ret = buf_read(b, engine.err);

	if (is_interface(b)) return;
	if (ret <= 0) {
		if (b->pos < b->len) buf_add(b, "\n", 1);
		close(engine.err);
		engine.err = -1;
	}
	while (b->pos < b->len && (nl = strchr(b->data + b->pos, '\n'))) {
		size_t len = nl - (b->data + b->pos) + 1;
		// steer.py joins no agent, that is how it should be
		if (!memmem(b->data + b->pos, len, "'noetty_steer' joins no agent", 29)) {
			ui_newline();
			ui_text(DIM, b->data + b->pos, len);
		}
		buf_consume(b, len);
		if (!b->data) return;
	}
}

static void read_signals(void) {
	char sigs[32];
	ssize_t n = read(sigpipe[0], sigs, sizeof(sigs));

	for (ssize_t i = 0; i < n; i++) switch (sigs[i]) {
		case SIGINT:
			if (st.asks) {
				ui_clear_line();
				ask_deny("", 1);
				st.interrupted = 0;
				interrupt();
			} else if (st.busy) interrupt();
			else ui_clear_line();
			break;
		case SIGWINCH:
			ui_resize();
			break;
		case SIGTSTP:
			ui_suspend();
			break;
		default:
			quit();
	}
}

static void show_prompt(void) {
	if (st.asks && !st.asks->printed) {
		ask_print(st.asks);
		st.asking = 0;
	}
	// who is typing something else must not approve anything by accident
	if (st.asks && !st.asking && !ui_typed() && now() - st.key_since > ASK_SILENCE) {
		st.asking = 1;
		st.ask_since = now();
	}
	if (!st.asking) ui_set_prompt(PROMPT, 1);
	else ui_set_prompt(ask_questions(st.asks)?ANSWER_PROMPT:ASK_PROMPT, 0);
}

static void print_tokens(buf_t *b, long long n) {
	if (n < 1000) buf_printf(b, "%lld", n);
	else if (n < 100000) buf_printf(b, "%.1fk", n/1000.0);
	else if (n < 1000000) buf_printf(b, "%lldk", n/1000);
	else buf_printf(b, "%.1fM", n/1000000.0);
}

/* what we are waiting for: the model, or something on this computer */
static void print_activity(buf_t *b, const net_t *net) {
	static const char *states[] = { "", "connecting", "sending", "waiting", "receiving" };

	if (st.tools) {
		int more = -1;
		for (tool_t *t = st.tools; t; t = t->next) more++;
		buf_printf(b, " running %s", st.tools->name);
		if (more) buf_printf(b, " and %d more", more);
		buf_printf(b, " %.0f s |", now() - st.tools->since);
	}
	if (!net->active) {
		if (net->failed) buf_printf(b, " request failed%s |", st.busy?", trying again":"");
		return;
	}
	// not at every byte, nobody can read that
	if (now() - st.net_since >= NET_TIME) {
		st.net_since = now();
		st.in = net->in/1000;
		st.out = net->out/1000;
	}
	if (net->state == NET_RECEIVING && net->silence >= STALL_TIME) buf_printf(b, " STALLED");
	else buf_printf(b, " %s", states[net->state]);
	if (net->silence >= 1 && (net->state != NET_RECEIVING || net->silence >= STALL_TIME))
		buf_printf(b, " %.0f s", net->silence);
	if (net->active > 1) buf_printf(b, " (%d requests)", net->active);
	buf_printf(b, " in %.1f out %.1f kB/s |", st.in, st.out);
}

/* the work directory, without its first parts if there is no room for them,
 * or nothing at all if even the last part does not fit */
static void print_cwd(buf_t *b) {
	int room = ui_width() - 1 - ui_text_width(b->data, b->len) - 3;	// "| " and " "
	const char *home = getenv("HOME"), *s = st.cwd, *before = "";
	size_t len = strlen(home);

	if (len > 1 && !strncmp(s, home, len) && (!s[len] || s[len] == '/')) {
		before = "~";
		s += len;
	}
	while (ui_text_width(before, strlen(before)) + ui_text_width(s, strlen(s)) > room) {
		before = "...";
		if (!*s || !(s = strchr(s + 1, '/'))) return;
	}
	if (*before || *s) buf_printf(b, "| %s%s ", before, s);
}

static void show_status(void) {
	buf_t b = { 0 };
	int narrow = ui_width() < 100;
	net_t net;

	proxy_net(&net);
	st.net_active = net.active;
	if (st.quitting) buf_printf(&b, " stopping noeta ");
	else if (!st.session) buf_printf(&b, " starting noeta ");
	else if (st.replaying) buf_printf(&b, " reading the history ");
	else {
		if (st.asks && !st.asking)
			buf_printf(&b, " noeta has a question, first send or clear your line |");
		else if (st.asks) buf_printf(&b, " noeta has a question |");
		else if (st.busy && narrow && !st.interrupted && (st.tools || net.active));
		else if (st.busy) buf_printf(&b, " %s %.0f s |", st.interrupted?"interrupting":"busy",
				now() - st.busy_since);
		else buf_printf(&b, " ready |");
		print_activity(&b, &net);
		buf_printf(&b, " %s | context ", st.model);
		if (!narrow || !st.window) print_tokens(&b, st.context);
		if (!narrow && st.window) {
			buf_printf(&b, "/");
			print_tokens(&b, st.window);
			buf_printf(&b, " ");
		}
		if (st.window) buf_printf(&b, "%.0f%%", 100.0*st.context/st.window);
		buf_printf(&b, " | $%.4f | %s ", st.cost, st.mode);
		print_cwd(&b);
	}
	ui_status(b.data);
	buf_free(&b);
}

static void check_proxy(void) {
	char *trouble = proxy_trouble();

	if (trouble) {
		ui_newline();
		ui_printf(RED, "%s\n", trouble);
		free(trouble);
	}
	if (!proxy_log_error() || st.log_warned) return;
	st.log_warned = 1;
	ui_newline();
	ui_printf(RED, "warning: the log is NOT complete: %s\n", proxy_log_error());
}

static void loop(void) {
	while (engine.out >= 0 || engine.err >= 0) {
		struct curl_waitfd w[5] = { 0 };
		int n = 0, in = -1, out = -1, err = -1, tty;

		show_prompt();
		show_status();
		ui_flush();
		if (ui_input_queued()) continue;

		w[n].fd = sigpipe[0];
		w[n++].events = CURL_WAIT_POLLIN;
		if (engine.out >= 0) {
			w[n].fd = engine.out;
			w[out = n++].events = CURL_WAIT_POLLIN;
		}
		if (engine.err >= 0) {
			w[n].fd = engine.err;
			w[err = n++].events = CURL_WAIT_POLLIN;
		}
		if (engine.in >= 0 && engine.to.pos < engine.to.len) {
			w[n].fd = engine.in;
			w[in = n++].events = CURL_WAIT_POLLOUT;
		}
		w[n].fd = STDIN_FILENO;
		w[tty = n++].events = CURL_WAIT_POLLIN;
		proxy_poll(w, n, ui_resizing()?20:st.asks?250:(st.busy || st.quitting || st.net_active)?1000:60000);
		check_proxy();

		if (w[0].revents) read_signals();
		if (w[tty].revents & CURL_WAIT_POLLIN) {
			st.key_since = now();
			ui_input();
		} else if (w[tty].revents) quit();	// the terminal is gone
		if (out >= 0 && w[out].revents) read_engine();
		if (err >= 0 && engine.err >= 0 && w[err].revents) read_errors();
		if (in >= 0 && w[in].revents && buf_write(&engine.to, engine.in)) {
			close(engine.in);
			engine.in = -1;
		}

		if (st.quitting) {
			double t = now() - st.quit_since;
			if (engine.in >= 0 && engine.to.pos == engine.to.len) {
				// end of input, noeta stops when its work is done
				close(engine.in);
				engine.in = -1;
			}
			if (t > QUIT_TIME && !st.killed) {
				kill(engine.pid, SIGTERM);
				st.killed = 1;
			} else if (t > QUIT_TIME + 3) {
				kill(engine.pid, SIGKILL);
				break;
			}
		}
	}
}

/* finding out where the model is */

static void noeta_home(char *path, size_t len, const char *file) {
	const char *home = getenv("NOETA_HOME");

	if (home && *home) snprintf(path, len, "%s/%s", home, file);
	else snprintf(path, len, "%s/.noeta/%s", getenv("HOME"), file);
}

/* the environment variables in a settings file go above our own */
static void read_settings(const char *path, int always, char **provider, char **base_url) {
	json_error_t err;
	json_t *j, *env;
	const char *pr, *url;

	if (access(path, F_OK)) return;
	if (!(j = json_load_file(path, 0, &err)))
		FATAL("%s:%d: %s, use --base-url and --provider", path, err.line, err.text);
	env = json_object_get(j, "env");
	pr = json_string_value(json_object_get(env, "NOETA_PROVIDER"));
	url = json_string_value(json_object_get(env, "NOETA_BASE_URL"));
	// only if noeta trusts the project; we do not guess, because the
	// key of one provider must not go to another
	if (!always && (pr || url)) FATAL("%s sets the provider or its base URL, "
			"give --base-url and --provider on the command line", path);
	set_str(provider, pr);
	set_str(base_url, url);
	json_decref(j);
}

/* the top level of config.toml, no more TOML than we need */
static void read_config(char **provider, char **base_url) {
	char path[4096], *line = NULL;
	size_t size = 0;
	FILE *fp;

	noeta_home(path, sizeof(path), "config.toml");
	if (!(fp = fopen(path, "r"))) return;
	while (getline(&line, &size, fp) > 0) {
		char *s = line + strspn(line, " \t"), **dst, *end, q;
		if (*s == '[') break;
		if (!strncmp(s, "base_url", 8)) {
			dst = base_url;
			s += 8;
		} else if (!strncmp(s, "provider", 8)) {
			dst = provider;
			s += 8;
		} else continue;
		s += strspn(s, " \t");
		if (*s != '=') continue;
		s += 1 + strspn(s + 1, " \t");
		q = *s++;
		if ((q != '"' && q != '\'') || !(end = strchr(s, q)) || memchr(s, '\\', end - s))
			FATAL("%s: cannot read this line, use --base-url and --provider: %s", path, line);
		*end = '\0';
		if (!*dst) *dst = estrdup(s);
	}
	free(line);
	fclose(fp);
}

static char *find_upstream(char **args, char **provider) {
	char *base_url = NULL, *arg_url = NULL, *arg_provider = NULL, path[4096];
	const char *project = ".";
	int settings = 0;

	for (char **a = args; *a; a++) {
		char **dst = !strncmp(*a, "--base-url", 10)?&arg_url:
			!strncmp(*a, "--provider", 10)?&arg_provider:NULL;
		if (!strncmp(*a, "--settings", 10) || !strncmp(*a, "--setting-sources", 17)) settings = 1;
		if (!strcmp(*a, "--cwd") && a[1]) project = a[1];
		else if (!strncmp(*a, "--cwd=", 6)) project = *a + 6;
		if (!dst) continue;
		if ((*a)[10] == '=') set_str(dst, *a + 11);
		else if (!(*a)[10] && a[1]) set_str(dst, a[1]);
	}

	if (!arg_url || !arg_provider) {
		if (settings) FATAL("--settings and --setting-sources need --base-url and --provider too");
		set_str(provider, getenv("NOETA_PROVIDER"));
		set_str(&base_url, getenv("NOETA_BASE_URL"));
		noeta_home(path, sizeof(path), "settings.json");
		read_settings(path, 1, provider, &base_url);
		snprintf(path, sizeof(path), "%s/.noeta/settings.json", project);
		read_settings(path, 0, provider, &base_url);
		snprintf(path, sizeof(path), "%s/.noeta/settings.local.json", project);
		read_settings(path, 0, provider, &base_url);
		read_settings("/etc/noeta/managed-settings.json", 1, provider, &base_url);
		if (*provider && !**provider) {
			free(*provider);
			*provider = NULL;
		}
		if (base_url && !*base_url) {
			free(base_url);
			base_url = NULL;
		}
		read_config(provider, &base_url);
	}
	if (arg_provider) {
		free(*provider);
		*provider = arg_provider;
	}
	if (arg_url) {
		free(base_url);
		base_url = arg_url;
	}
	if (!*provider) *provider = estrdup("anthropic");
	if (strcmp(*provider, "anthropic") && strcmp(*provider, "openai_compat") &&
			strcmp(*provider, "openai_responses"))
		FATAL("cannot log provider %s, only anthropic, openai_compat and "
				"openai_responses; give --provider and --base-url", *provider);
	if (!base_url) {
		if (strcmp(*provider, "anthropic")) FATAL("provider %s needs --base-url", *provider);
		base_url = estrdup("https://api.anthropic.com");
	}

	return base_url;
}

/* the plugin is compiled in, noeta wants a file */
static char *write_steer(const char *state) {
	char *path = easprintf("%s/noetty_steer.py", state), *tmp = easprintf("%s/.steer-XXXXXX", state);
	int fd = mkostemp(tmp, O_CLOEXEC);

	// rename, because another noetty may be starting
	if (fd < 0 || write(fd, steer_py, steer_py_len) != (ssize_t)steer_py_len || close(fd) ||
			rename(tmp, path)) FATAL_errno("writing %s", path);
	free(tmp);

	return path;
}

/* the directory where noeta will work, or NULL if the options already tell
 * which session we want */
static const char *choose_where(char **args) {
	static const char *options[] = { "--continue", "--resume", "--session-id", "--fork-session",
		"--server", NULL };
	const char *cwd = ".";

	for (char **a = args; *a; a++) {
		if (!strcmp(*a, "-c") || !strncmp(*a, "-r", 2)) return NULL;
		for (const char **o = options; *o; o++)
			if (!strncmp(*a, *o, strlen(*o))) return NULL;
		if (!strcmp(*a, "--cwd") && a[1]) cwd = a[1];
		else if (!strncmp(*a, "--cwd=", 6)) cwd = *a + 6;
	}

	return cwd;
}

static void make_dirs(const char *path) {
	char *copy = estrdup(path);

	for (char *s = copy + 1; ; s++) if (*s == '/' || !*s) {
		char c = *s;
		*s = '\0';
		if (mkdir(copy, 0700) && errno != EEXIST) FATAL_errno("mkdir %s", copy);
		if (!(*s = c)) break;
	}
	free(copy);
}

static void usage(void) {
	printf("usage: %s [-n NOETA] [-L LOGDIR] [-F] [-M] [-R] [-N] [options of noeta]\n"
		"       %s [-L LOGDIR] -l\n"
		"       %s -C LOG\n\n"
		"  -n NOETA   the noeta program (default: noeta)\n"
		"  -L LOGDIR  where the logs go (default: ~/.local/state/noetty)\n"
		"  -F         show everything of a tool, while it happens (/full)\n"
		"  -M         do not let the agent search the logs\n"
		"  -R         log a reply as it arrived, in pieces\n"
		"  -N         a new conversation, do not ask about earlier ones\n"
		"  -l         list the sessions in the logs, for -r\n"
		"  -C LOG     print an old log, with the pieces put together\n"
		"  -h         this text\n\n"
		"Options of noeta that are useful here: -c (continue the last session in\n"
		"this directory), -r ID (continue session ID), --model, --effort,\n"
		"--permission-mode, --provider, --base-url, --cwd.\n", exec_name, exec_name, exec_name);
}

int main(int argc, char **argv) {
	char *noeta = "noeta", *logdir = NULL, *state, *histfile, *steer, *provider = NULL, *upstream;
	const char *xdg = getenv("XDG_STATE_HOME");
	struct sigaction sa = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGWINCH, SIGTSTP };
	int i, n = 0, status = 0, list = 0, fresh = 0, search = 1;
	const char *where;
	char **args, *resume = NULL, *mcp = NULL;

	verbose_init(argv[0]);
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage();
			return 0;
		} else if (!strcmp(argv[i], "-n") && i + 1 < argc) noeta = argv[++i];
		else if (!strcmp(argv[i], "-L") && i + 1 < argc) logdir = argv[++i];
		else if (!strcmp(argv[i], "-R")) proxy_raw = 1;
		else if (!strcmp(argv[i], "-F")) st.full = 1;
		else if (!strcmp(argv[i], "-M")) search = 0;
		else if (!strcmp(argv[i], "--mcp") && i + 1 < argc) return mcp_serve(argv[i+1]);
		else if (!strcmp(argv[i], "-l")) list = 1;
		else if (!strcmp(argv[i], "-N")) fresh = 1;
		else if (!strcmp(argv[i], "-C") && i + 1 < argc) {
			sse_convert_log(argv[i+1]);
			return 0;
		}
		else break;
	}
	if (!getenv("HOME")) FATAL("HOME is not set");
	if (!list && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)))
		FATAL("needs a terminal, in a script use noeta -p");

	state = (xdg && *xdg)?easprintf("%s/noetty", xdg):
		easprintf("%s/.local/state/noetty", getenv("HOME"));
	make_dirs(state);
	if (logdir) make_dirs(logdir);
	if (list) {
		sessions_list(logdir?logdir:state);
		free(state);
		return 0;
	}
	histfile = easprintf("%s/history", state);
	steer = write_steer(state);

	upstream = find_upstream(argv + i, &provider);
	if (!fresh && (where = choose_where(argv + i)))
		resume = sessions_choose(logdir?logdir:state, where);
	proxy_init(upstream, logdir?logdir:state);
	proxy_log_note("upstream", "url", upstream);

	if (search) mcp = mcp_config(proxy_logfile());

	// our options come last, there the last one wins
	args = ecalloc(argc - i + 28, sizeof(*args));
	args[n++] = noeta;
	while (i < argc) args[n++] = argv[i++];
	if (resume) {
		args[n++] = "-r";
		args[n++] = resume;
	}
	args[n++] = "-p";
	args[n++] = "--input-format=stream-json";
	args[n++] = "--output-format=stream-json";
	args[n++] = "--verbose";
	args[n++] = "--include-partial-messages";
	args[n++] = "--permission-prompt-tool=stdio";
	args[n++] = "--plugin-dir";
	args[n++] = steer;
	if (mcp) {
		args[n++] = "--mcp-config";
		args[n++] = mcp;
		args[n++] = "--allowedTools";
		args[n++] = "mcp__noetty";
	}
	args[n++] = "--provider";
	args[n++] = provider;
	args[n++] = "--base-url";
	args[n++] = (char*)proxy_url();

	if (pipe2(sigpipe, O_CLOEXEC|O_NONBLOCK)) FATAL_errno("pipe2()");
	signal(SIGPIPE, SIG_IGN);
	engine_start(args);
	umask(0077);
	ui_init(on_line, histfile);
	ui_set_paste(on_paste);
	for (size_t j = 0; j < sizeof(sigs)/sizeof(sigs[0]); j++) sigaction(sigs[j], &sa, NULL);

	loop();

	while (waitpid(engine.pid, &status, 0) < 0 && errno == EINTR);
	if (st.session && !st.killed)
		ui_printf(DIM, "to continue: %s -r %s\nlog: %s\n", exec_name, st.session, proxy_logfile());
	ui_free();
	proxy_free();

	while (st.asks) {
		ask_t *a = st.asks;
		st.asks = a->next;
		json_decref(a->msg);
		json_decref(a->answers);
		free(a);
	}
	tool_stop(NULL);
	while (st.waiting) {
		waiting_t *w = st.waiting;
		st.waiting = w->next;
		free(w->text);
		free(w);
	}
	buf_free(&engine.to);
	buf_free(&engine.from);
	buf_free(&engine.errs);
	free(st.session);
	free(st.mode);
	free(st.model);
	free(st.new_model);
	free(st.cwd);
	free(args);
	free(provider);
	free(upstream);
	free(state);
	free(histfile);
	free(steer);
	free(mcp);
	images_free();
	free(resume);
	live_free();
	free(st.last_call);
	json_decref(st.last_input);

	if (st.not_ours) FATAL("%s started its own user interface instead of noeta -p. If it is a "
			"script, it must pass on its arguments: exec noeta \"$@\"", noeta);

	// a result with an error gives 1, that is no reason to complain
	return (WIFEXITED(status) && st.nrequest + proxy_requests() == 0)?WEXITSTATUS(status):0;
}
