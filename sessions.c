/* sessions.c - lists the sessions in the logs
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
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <jansson.h>
#include "verbose.h"
#include "buf.h"
#include "sessions.h"
#include "ui.h"

#define MAX_LINES	50	// what we need is at the start of a log
#define DIR_WIDTH	24	// longer ones lose their first parts
#define DIR_NARROW	14	// below 100 columns
#define MAX_CHOICES	9
#define PIPE_WIDTH	200	// if we do not print to a terminal

typedef struct session_s {
	struct session_s *next;
	char *id, *cwd, *prompt;
	time_t used;
} session_t;

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

static void session_free(session_t *s) {
	free(s->id);
	free(s->cwd);
	free(s->prompt);
	free(s);
}

/* logs did not always have the directory, but noeta tells it to the model */
char *sessions_cwd(const char *line) {
	static const char *label = "Primary working directory: ";
	const char *s = strstr(line, label), *end;

	if (!s) return NULL;
	s += strlen(label);
	// we are inside JSON, there a newline is \n
	end = s + strcspn(s, "\\\"");

	return strndup(s, end - s);
}

/* the first thing in the conversation that is not from noeta itself */
static const char *first_prompt(const json_t *body) {
	json_t *m, *b, *content;
	size_t i, k;

	json_array_foreach(json_object_get(body, "messages"), i, m) {
		if (strcmp(str(m, "role"), "user")) continue;
		content = json_object_get(m, "content");
		if (json_is_string(content) &&
				strncmp(json_string_value(content), "<system-reminder>", 17))
			return json_string_value(content);
		json_array_foreach(content, k, b)
			if (*str(b, "text") && strncmp(str(b, "text"), "<system-reminder>", 17))
				return str(b, "text");
	}

	return NULL;
}

static session_t *read_log(const char *path) {
	session_t *s;
	struct stat st;
	char *line = NULL;
	size_t size = 0;
	FILE *fp = fopen(path, "r");

	if (!fp) {
		WARNING("opening %s: %s", path, strerror(errno));
		return NULL;
	}
	s = ecalloc(1, sizeof(*s));
	if (!fstat(fileno(fp), &st)) s->used = st.st_mtime;
	for (int i = 0; i < MAX_LINES && !s->prompt && getline(&line, &size, fp) > 0; i++) {
		json_t *j = json_loads(line, JSON_ALLOW_NUL, NULL);
		if (!strcmp(str(j, "type"), "session") && !s->id) {
			s->id = estrdup(str(j, "session_id"));
			if (*str(j, "cwd")) s->cwd = estrdup(str(j, "cwd"));
		} else if (s->id && !strcmp(str(j, "type"), "request")) {
			const char *prompt = first_prompt(json_object_get(j, "body"));
			if (prompt) s->prompt = estrdup(prompt);
			if (prompt && !s->cwd) s->cwd = sessions_cwd(line);
		}
		json_decref(j);
	}
	free(line);
	fclose(fp);
	// without a prompt there is nothing to go on with
	if (!s->id || !s->prompt) {
		session_free(s);
		return NULL;
	}

	return s;
}

int sessions_is_log(const struct dirent *d) {
	size_t len = strlen(d->d_name);

	return len > 6 && !strcmp(d->d_name + len - 6, ".jsonl");
}

static int by_time(const void *a, const void *b) {
	const session_t *s = *(session_t *const*)a, *t = *(session_t *const*)b;

	return (s->used > t->used) - (s->used < t->used);
}

static void print_session(const session_t *s, int width) {
	const char *home = getenv("HOME"), *cwd = s->cwd?s->cwd:"?";
	size_t len = home?strlen(home):0;
	char date[32], *dir, *text;
	const char *part;
	struct tm tm;
	int used, max = width < 100?DIR_NARROW:DIR_WIDTH;

	localtime_r(&s->used, &tm);
	strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &tm);
	if (len > 1 && !strncmp(cwd, home, len) && (!cwd[len] || cwd[len] == '/'))
		text = easprintf("~%s", cwd + len);
	else text = estrdup(cwd);
	dir = ui_one_line(text, 4096);
	free(text);
	for (part = dir; width < PIPE_WIDTH && ui_text_width(part, strlen(part)) +
			(part == dir?0:3) > max && strchr(part + 1, '/'); part = strchr(part + 1, '/'));
	if (part != dir) {
		text = easprintf("...%s", part);
		free(dir);
		dir = text;
	}
	used = printf("%s  %s  ", date, s->id) + ui_text_width(dir, strlen(dir));
	printf("%s", dir);
	// the prompts below each other, if the directory is not too long
	for (int i = ui_text_width(dir, strlen(dir)); i < max; i++, used++) putchar(' ');
	free(dir);
	text = ui_one_line(s->prompt, width - used - 2 > 10?width - used - 2:10);
	printf("  %s\n", text);
	free(text);
}

/* an array with all sessions, the last one used at the end */
static session_t **load_sessions(const char *logdir, int *count) {
	struct dirent **names;
	session_t *all = NULL, *s, *t, **list;
	int n = scandir(logdir, &names, sessions_is_log, alphasort);

	*count = 0;
	if (n < 0) FATAL_errno("reading %s", logdir);
	// a session that was continued has more than one log
	for (int i = 0; i < n; i++) {
		char *path = easprintf("%s/%s", logdir, names[i]->d_name);
		if ((s = read_log(path))) {
			for (t = all; t && strcmp(t->id, s->id); t = t->next);
			if (t) {
				if (s->used > t->used) t->used = s->used;
				session_free(s);
			} else {
				s->next = all;
				all = s;
				(*count)++;
			}
		}
		free(path);
		free(names[i]);
	}
	free(names);

	list = ecalloc(*count + 1, sizeof(*list));
	for (s = all, n = 0; s; s = s->next) list[n++] = s;
	qsort(list, *count, sizeof(*list), by_time);

	return list;
}

json_t *sessions_json(const char *logdir) {
	json_t *all = json_array();
	int count;
	session_t **list = load_sessions(logdir, &count);

	while (count--) {
		session_t *s = list[count];
		char *text = ui_one_line(s->prompt, PIPE_WIDTH);
		json_array_append_new(all, json_pack("{ss,ss,ss,sI}", "id", s->id, "cwd", s->cwd?s->cwd:"",
					"title", text, "used", (json_int_t)s->used));
		free(text);
		session_free(s);
	}
	free(list);

	return all;
}

static int screen_width(void) {
	struct winsize w;

	return (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) && w.ws_col)?w.ws_col:PIPE_WIDTH;
}

void sessions_list(const char *logdir) {
	int count, width = screen_width();
	session_t **list = load_sessions(logdir, &count);

	for (int i = 0; i < count; i++) {
		print_session(list[i], width);
		session_free(list[i]);
	}
	free(list);
	if (!count) printf("no sessions in %s\n", logdir);
}

int sessions_same_dir(const char *a, const char *b) {
	struct stat s, t;

	if (!strcmp(a, b)) return 1;
	return !stat(a, &s) && !stat(b, &t) && s.st_dev == t.st_dev && s.st_ino == t.st_ino;
}

/* ask until there is a good answer, returns 0 for a new conversation */
static int ask_choice(int n) {
	char line[64], *end;
	long choice;

	while (1) {
		if (n > 1) printf("continue 1-%d, or enter for a new conversation: ", n);
		else printf("1 to continue, or enter for a new conversation: ");
		fflush(stdout);
		if (!fgets(line, sizeof(line), stdin)) {
			// ctrl-d
			printf("\n");
			exit(0);
		}
		choice = strtol(line, &end, 10);
		if (end == line && line[strspn(line, " \t\n")] == '\0') return 0;
		if (end != line && end[strspn(end, " \t\n")] == '\0' && choice >= 1 && choice <= n)
			return choice;
	}
}

char *sessions_choose(const char *logdir, const char *cwd) {
	int count, n = 0, width = screen_width(), choice;
	session_t **list = load_sessions(logdir, &count), *here[MAX_CHOICES];
	char *id = NULL;

	for (int i = count - 1; i >= 0 && n < MAX_CHOICES; i--)
		if (list[i]->cwd && sessions_same_dir(list[i]->cwd, cwd)) here[n++] = list[i];
	if (n) {
		printf("earlier conversations in this directory:\n");
		for (int i = 0; i < n; i++) {
			char date[32], *text = ui_one_line(here[i]->prompt, width > 40?width - 24:16);
			struct tm tm;
			localtime_r(&here[i]->used, &tm);
			strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &tm);
			printf("  %d  %s  %s\n", i + 1, date, text);
			free(text);
		}
		if ((choice = ask_choice(n))) id = estrdup(here[choice-1]->id);
	}
	for (int i = 0; i < count; i++) session_free(list[i]);
	free(list);

	return id;
}
