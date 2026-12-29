/* engine.c - starts noeta, with our plugin and between it and the model our proxy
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
#include <unistd.h>
#include <sys/stat.h>
#include <jansson.h>
#include "verbose.h"
#include "buf.h"
#include "engine.h"
#include "mcp.h"
#include "proxy.h"

extern const char steer_py[];
extern const size_t steer_py_len;

static struct {
	char *steer, *provider, *mcp, *resume;
	char **args;
} e;

static void set_str(char **dst, const char *src) {
	if (!src) return;
	free(*dst);
	*dst = estrdup(src);
}

void engine_make_dirs(const char *path) {
	char *copy = estrdup(path);

	for (char *s = copy + 1; ; s++) if (*s == '/' || !*s) {
		char c = *s;
		*s = '\0';
		if (mkdir(copy, 0700) && errno != EEXIST) FATAL_errno("mkdir %s", copy);
		if (!(*s = c)) break;
	}
	free(copy);
}

char *engine_state_dir(void) {
	const char *xdg = getenv("XDG_STATE_HOME");
	char *state;

	if (!getenv("HOME")) FATAL("HOME is not set");
	// noeweb uses the same, the sessions are the same
	state = (xdg && *xdg)?easprintf("%s/noetty", xdg):
		easprintf("%s/.local/state/noetty", getenv("HOME"));
	engine_make_dirs(state);

	return state;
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

char **engine_prepare(const engine_options_t *o, char **more) {
	char *upstream = find_upstream(more, &e.provider);
	int n = 0, count = 0;

	e.steer = write_steer(o->state);
	proxy_init(upstream, o->logdir?o->logdir:o->state);
	proxy_log_note("upstream", "url", upstream);
	free(upstream);
	if (o->search) e.mcp = mcp_config(proxy_logfile());

	// our options come last, there the last one wins
	while (more[count]) count++;
	e.args = ecalloc(count + 28, sizeof(*e.args));
	e.args[n++] = (char*)o->noeta;
	while (*more) e.args[n++] = *more++;
	if (o->resume) {
		e.args[n++] = "-r";
		e.args[n++] = e.resume = estrdup(o->resume);
	}
	e.args[n++] = "-p";
	e.args[n++] = "--input-format=stream-json";
	e.args[n++] = "--output-format=stream-json";
	e.args[n++] = "--verbose";
	e.args[n++] = "--include-partial-messages";
	e.args[n++] = "--permission-prompt-tool=stdio";
	e.args[n++] = "--plugin-dir";
	e.args[n++] = e.steer;
	if (e.mcp) {
		e.args[n++] = "--mcp-config";
		e.args[n++] = e.mcp;
		e.args[n++] = "--allowedTools";
		e.args[n++] = "mcp__noetty";
	}
	e.args[n++] = "--provider";
	e.args[n++] = e.provider;
	e.args[n++] = "--base-url";
	e.args[n++] = (char*)proxy_url();

	return e.args;
}

pid_t engine_start(char **argv, int *in_fd, int *out_fd, int *err_fd) {
	int in[2], out[2], err[2] = { -1, 2 };
	pid_t pid;

	if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || (err_fd && pipe2(err, O_CLOEXEC)))
		FATAL_errno("pipe2()");
	if ((pid = fork()) < 0) FATAL_errno("fork()");
	if (!pid) {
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
	*in_fd = in[1];
	*out_fd = out[0];
	if (err_fd) {
		close(err[1]);
		*err_fd = err[0];
	}
	// noeta may be busy writing to us, waiting for each other is no good
	fcntl(*in_fd, F_SETFL, O_NONBLOCK);

	return pid;
}

void engine_free(void) {
	free(e.steer);
	free(e.provider);
	free(e.mcp);
	free(e.resume);
	free(e.args);
	memset(&e, 0, sizeof(e));
}
