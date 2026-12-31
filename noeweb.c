/* noeweb.c - web front end for noeta, for more than one conversation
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
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <jansson.h>
#include "verbose.h"
#include "buf.h"
#include "chat.h"
#include "engine.h"
#include "http.h"
#include "mcp.h"
#include "proxy.h"
#include "sessions.h"
#include "talk.h"
#include "worker.h"
#include "xmpp.h"

#define PORT		8420
#define IDLE		60	// minutes
#define ALIVE_TIME	20	// seconds, web servers in front of us give up after a minute or so
#define MAX_DIRS	200
#define LOGOUT_USER	"logout"	// not a real account

typedef struct file_s {
	const char *path, *type, *data;
	const size_t *len;
} file_t;

#define FILE_DATA(name)	extern const char web_##name[]; extern const size_t web_##name##_len;
FILE_DATA(index_html) FILE_DATA(app_js) FILE_DATA(markdown_js) FILE_DATA(style_css) FILE_DATA(icon_svg)
FILE_DATA(logout_html)

static const file_t files[] = {
	{ "/", "text/html; charset=utf-8", web_index_html, &web_index_html_len },
	{ "/app.js", "text/javascript; charset=utf-8", web_app_js, &web_app_js_len },
	{ "/markdown.js", "text/javascript; charset=utf-8", web_markdown_js, &web_markdown_js_len },
	{ "/style.css", "text/css; charset=utf-8", web_style_css, &web_style_css_len },
	{ "/icon.svg", "image/svg+xml", web_icon_svg, &web_icon_svg_len },
};

static struct {
	int port;
	char *key;		// who has this may use us
	char *cookie;		// its name
	const char *logdir, *realm;
	int changed;		// the list of conversations
} w = { .port = PORT, .realm = "noeweb" };

static int sigpipe[2];

static void on_signal(int sig) {
	int saved = errno;
	char c = sig;

	if (write(sigpipe[1], &c, 1) < 0) {}
	errno = saved;
}

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

/* NULL if it is empty */
static const char *str_or_null(const json_t *o, const char *key) {
	const char *s = str(o, key);
	return *s?s:NULL;
}

static void reply_text(http_t *c, int status, const char *text) {
	http_reply(c, status, "text/plain; charset=utf-8", NULL, text, strlen(text));
}

// takes ownership of j
static void reply_json(http_t *c, int status, json_t *j) {
	char *s = j?json_dumps(j, JSON_COMPACT|JSON_ENCODE_ANY):NULL;

	json_decref(j);
	if (s) http_reply(c, status, "application/json", NULL, s, strlen(s));
	free(s);
}

/* wrong is NULL if all is well */
static void reply_result(http_t *c, const char *wrong) {
	reply_json(c, wrong?409:200, wrong?json_pack("{ss}", "error", wrong):json_pack("{sb}", "ok", 1));
}

/* who may use this */

/* Everybody on this computer can connect to us, and every web page in a browser
 * on it too. So there is a secret key. A browser gets it from the URL that we
 * print, and keeps it in a cookie; a web server in front of us sends it in a
 * header (after it checked who is there) */
static char *read_key(const char *state) {
	char *path = easprintf("%s/noeweb.key", state), *tmp, key[65] = "";
	unsigned char r[32];
	ssize_t n = 0;
	int fd = open(path, O_RDONLY|O_CLOEXEC);

	if (fd < 0 && errno != ENOENT) FATAL_errno("opening %s", path);
	if (fd >= 0) {
		n = read(fd, key, 64);
		close(fd);
		if (n != 64 || strspn(key, "0123456789abcdef") != 64)
			FATAL("%s is damaged, remove it to get a new key", path);
	} else {
		if (getrandom(r, sizeof(r), 0) != sizeof(r)) FATAL_errno("getrandom()");
		for (int i = 0; i < 32; i++) sprintf(key + 2*i, "%02x", r[i]);
		tmp = easprintf("%s/.key-XXXXXX", state);
		// mode 0600, complete or not at all
		if ((fd = mkostemp(tmp, O_CLOEXEC)) < 0 || write(fd, key, 64) != 64 ||
				write(fd, "\n", 1) != 1 || close(fd) || rename(tmp, path))
			FATAL_errno("writing %s", path);
		free(tmp);
	}
	free(path);

	return estrdup(key);
}

/* takes as long for every wrong key */
static int is_key(const char *s) {
	unsigned char diff = 0;

	if (!s || strlen(s) != 64) return 0;
	for (int i = 0; i < 64; i++) diff |= s[i]^w.key[i];

	return !diff;
}

static int has_cookie(const http_t *c) {
	char *cookies = http_header(c, "Cookie"), *save, *s;
	size_t len = strlen(w.cookie);
	int ret = 0;

	for (s = cookies?strtok_r(cookies, "; ", &save):NULL; s; s = strtok_r(NULL, "; ", &save))
		if (!strncmp(s, w.cookie, len) && s[len] == '=') ret |= is_key(s + len + 1);
	free(cookies);

	return ret;
}

static int is_allowed(const http_t *c) {
	char *key = http_header(c, "X-Noeweb-Key");
	int ret = is_key(key);

	free(key);

	return ret || has_cookie(c);
}

/* the user name of a Basic login, that the web server in front of us checked,
 * or NULL */
static char *login_user(const http_t *c) {
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char *auth = http_header(c, "Authorization"), *user = NULL;
	unsigned int bits = 0, n = 0;
	buf_t b = { 0 };

	if (auth && !strncasecmp(auth, "Basic ", 6)) {
		buf_add(&b, "", 0);
		for (const char *s = auth + 6, *d; *s && (d = strchr(digits, *s)); s++) {
			bits = bits<<6 | (d - digits);
			n += 6;
			if (n >= 8) {
				char byte = bits>>(n -= 8);
				buf_add(&b, &byte, 1);
			}
		}
		if (strchr(b.data, ':')) user = strndup(b.data, strcspn(b.data, ":"));
		buf_free(&b);
	}
	free(auth);

	return user;
}

static void on_head(http_t *c) {
	char *key = NULL;

	// everybody may log out
	if (!strcmp(http_path(c), "/api/logout") && !strcmp(http_method(c), "GET")) return;
	if (!strcmp(http_path(c), "/") && (key = http_query(c, "key"))) {
		if (is_key(key)) {
			char *h = easprintf("Location: ./\r\nSet-Cookie: %s=%s; Path=/; HttpOnly; "
					"SameSite=Strict; Max-Age=31536000\r\n", w.cookie, w.key);
			http_reply(c, 303, "text/plain", h, "", 0);
			free(h);
		}
		free(key);
	}
	if (!is_allowed(c)) reply_text(c, 403, "Open the address that noeweb printed when it started, "
			"or see `noeweb -u`.\n");
	// a form or a script of another site cannot send this header
	else if (strcmp(http_method(c), "GET") && !(key = http_header(c, "X-Noeweb")))
		reply_text(c, 403, "not from another site\n");
	else if (strcmp(http_method(c), "GET")) free(key);
}

/* Browsers keep a Basic login until they are closed. The page asks for this
 * URL with the dummy login "logout". The first try, with the real login, gets a
 * 401, then the browser tries the dummy login. That gets 200, so the browser
 * keeps the dummy instead of the real one, and has to ask for a login at the
 * next page. The web server must not check the login for this path */
static void do_logout(http_t *c) {
	char *user, *page = http_query(c, "page"), *css = http_query(c, "css"), *h;

	// with the login "logout" nothing else can be loaded
	if (css) {
		http_reply(c, 200, "text/css; charset=utf-8", NULL, web_style_css, web_style_css_len);
		free(css);
		free(page);
		return;
	}
	user = login_user(c);

	h = easprintf("Set-Cookie: %s=; Path=/; HttpOnly; SameSite=Strict; Max-Age=0\r\n", w.cookie);
	if (page || (user && !strcmp(user, LOGOUT_USER))) {
		if (page) http_reply(c, 200, "text/html; charset=utf-8", h, web_logout_html, web_logout_html_len);
		else http_reply(c, 200, "application/json", h, "{\"ok\":true}", 11);
	} else {
		char *ask = easprintf("WWW-Authenticate: Basic realm=\"%s\"\r\n", w.realm);
		http_reply(c, 401, "text/plain", ask, "", 0);
		free(ask);
	}
	free(h);
	free(user);
	free(page);
}

/* the API */

static void do_me(http_t *c) {
	char *user = login_user(c);

	reply_json(c, 200, json_pack("{ss,ss}", "user", user?user:"", "home", getenv("HOME")));
	free(user);
}

/* directories that start with path, for completion */
static void do_dirs(http_t *c) {
	char *path = http_query(c, "path"), *full, *slash;
	json_t *list = json_array();
	struct dirent **names;
	int n;

	if (path && *path == '~') full = easprintf("%s%s", getenv("HOME"), path + 1);
	else full = estrdup(path?path:"");
	if ((slash = strrchr(full, '/'))) {
		char *dir = easprintf("%.*s/", (int)(slash - full), full);
		size_t len = strlen(slash + 1);
		n = scandir(dir, &names, NULL, alphasort);
		for (int i = 0; i < n; i++) {
			const char *name = names[i]->d_name;
			char *sub = easprintf("%s%s", dir, name);
			struct stat s;
			// hidden ones only if you ask for them
			if (strcmp(name, ".") && strcmp(name, "..") && !strncmp(name, slash + 1, len) &&
					(*name != '.' || len) && json_array_size(list) < MAX_DIRS &&
					!stat(sub, &s) && S_ISDIR(s.st_mode))
				json_array_append_new(list, json_string(sub));
			free(sub);
			free(names[i]);
		}
		if (n >= 0) free(names);
		free(dir);
	}
	free(full);
	free(path);
	reply_json(c, 200, list);
}

static void do_events(http_t *c) {
	char *key = http_query(c, "s"), *last = http_header(c, "Last-Event-ID"), *s;
	talk_t *t = key?talk_find(key):NULL;
	json_t *list = talk_list();

	if (t) talk_watch(t, c, last?strtoul(last, NULL, 10):0);
	else talk_watch_none(c);
	if (key && *key && !t) http_event(c, 0, "gone", "{}", 2);
	if ((s = json_dumps(list, JSON_COMPACT))) http_event(c, 0, "running", s, strlen(s));
	free(s);
	json_decref(list);
	free(key);
	free(last);
}

static void do_open(http_t *c, const json_t *body) {
	const char *resume = str_or_null(body, "resume"), *cwd = str(body, "cwd");
	const char *home = getenv("HOME");
	talk_t *t;
	char *dir;

	// the same session twice at the same time is a mess
	if (resume && (t = talk_find(resume))) {
		reply_json(c, 200, json_pack("{ss}", "key", talk_key(t)));
		return;
	}
	if (resume && (*resume == '-' || strlen(resume) > 100)) {
		reply_result(c, "that is not a session");
		return;
	}
	dir = *cwd == '~'?easprintf("%s%s", home, cwd + 1):estrdup(*cwd?cwd:home);
	if (*dir != '/') reply_result(c, "give the complete path of the directory");
	else if (!(t = talk_start(dir, resume, str_or_null(body, "model"), str_or_null(body, "mode")))) {
		char *wrong = easprintf("%s: %s", dir, strerror(errno));
		reply_result(c, wrong);
		free(wrong);
	} else reply_json(c, 200, json_pack("{ss}", "key", talk_key(t)));
	free(dir);
}

static void on_request(http_t *c) {
	const char *path = http_path(c), *data;
	int post = !strcmp(http_method(c), "POST");
	json_t *body;
	talk_t *t;
	size_t len;

	if (!post && strcmp(http_method(c), "GET")) {
		reply_text(c, 405, "only GET and POST\n");
		return;
	}
	if (!post) {
		for (size_t i = 0; i < sizeof(files)/sizeof(files[0]); i++) if (!strcmp(path, files[i].path)) {
			http_reply(c, 200, files[i].type, NULL, files[i].data, *files[i].len);
			return;
		}
		if (!strcmp(path, "/api/logout")) do_logout(c);
		else if (!strcmp(path, "/api/me")) do_me(c);
		else if (!strcmp(path, "/api/dirs")) do_dirs(c);
		else if (!strcmp(path, "/api/sessions")) reply_json(c, 200, sessions_json(w.logdir));
		else if (!strcmp(path, "/api/events")) do_events(c);
		else reply_text(c, 404, "not found\n");
		return;
	}
	data = http_body(c, &len);
	body = json_loadb(data, len, 0, NULL);
	if (!json_is_object(body)) {
		json_decref(body);
		reply_text(c, 400, "that is not a JSON object\n");
		return;
	}
	if (!strcmp(path, "/api/open")) do_open(c, body);
	else if (!(t = talk_find(str(body, "s")))) reply_result(c, "this conversation is not running");
	else if (!strcmp(path, "/api/prompt")) reply_result(c, talk_prompt(t, json_object_get(body, "content")));
	else if (!strcmp(path, "/api/control")) reply_result(c, talk_control(t, json_object_get(body, "request")));
	else if (!strcmp(path, "/api/answer")) reply_result(c, talk_answer(t, body));
	else if (!strcmp(path, "/api/interrupt")) {
		talk_interrupt(t);
		reply_result(c, NULL);
	} else if (!strcmp(path, "/api/stop")) {
		talk_stop(t);
		reply_result(c, NULL);
	} else reply_text(c, 404, "not found\n");
	json_decref(body);
}

static void on_changed(void) {
	w.changed = 1;
}

static void loop(int idle) {
	time_t alive = time(NULL);

	while (1) {
		size_t nc = chat_count(), nt = talk_count(), nh = http_count(), n = 1 + nc + nt + nh;
		struct pollfd *p = ecalloc(n, sizeof(*p));
		char sig;

		p[0] = (struct pollfd){ .fd = sigpipe[0], .events = POLLIN };
		chat_before(p + 1);
		talk_before(p + 1 + nc);
		http_before(p + 1 + nc + nt);
		if (poll(p, n, ALIVE_TIME*1000) < 0) {
			if (errno != EINTR) FATAL_errno("poll()");
			free(p);
			continue;
		}
		if (p[0].revents && read(sigpipe[0], &sig, 1) == 1) {
			free(p);
			return;
		}
		// these can start conversations, that must be after talk_after()
		talk_after(p + 1 + nc);
		chat_after(p + 1);
		http_after(p + 1 + nc + nt);
		free(p);
		if (time(NULL) - alive >= ALIVE_TIME) {
			alive = time(NULL);
			http_keep_alive();
			talk_expire(60*idle);
		}
		if (w.changed) {
			json_t *list = talk_list();
			char *s = json_dumps(list, JSON_COMPACT);
			w.changed = 0;
			if (s) talk_broadcast("running", s);
			free(s);
			json_decref(list);
		}
	}
}

static void usage(void) {
	printf("usage: %s [-p PORT] [-n NOETA] [-L LOGDIR] [-t MINUTES] [-x FILE] [-M] [-R]\n"
		"              [options of noeta]\n"
		"       %s [-p PORT] -u\n\n"
		"  -p PORT     listen on this port of 127.0.0.1 (default: %d)\n"
		"  -n NOETA    the noeta program (default: noeta)\n"
		"  -L LOGDIR   where the logs go (default: ~/.local/state/noetty, noetty has the same)\n"
		"  -t MINUTES  stop a conversation that nobody looks at and that does nothing, it can\n"
		"              be continued (default: %d, 0: never)\n"
		"  -M          do not let the agent search the logs\n"
		"  -R          log a reply as it arrived, in pieces\n"
		"  -r REALM    the AuthName of the web server in front of this (default: noeweb)\n"
		"  -x FILE     the account for XMPP (default: ~/.config/noeweb/xmpp.conf, if it is there)\n"
		"  -u          print the address to open in a browser on this computer\n"
		"  -k          print the key for a web server in front of this\n"
		"  -h          this text\n\n"
		"Options of noeta are for every conversation, for example --model or\n"
		"--permission-mode.\n", exec_name, exec_name, PORT, IDLE);
}

int main(int argc, char **argv) {
	struct sigaction sa = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
	engine_options_t o = { .noeta = "noeta", .search = 1 };
	int i, worker = 0, idle = IDLE, print = 0, own;
	char *state, *self, *xmpp = NULL;

	verbose_init(argv[0]);
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage();
			return 0;
		} else if (!strcmp(argv[i], "-p") && i + 1 < argc) w.port = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-n") && i + 1 < argc) o.noeta = argv[++i];
		else if (!strcmp(argv[i], "-L") && i + 1 < argc) o.logdir = argv[++i];
		else if (!strcmp(argv[i], "-t") && i + 1 < argc) idle = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-r") && i + 1 < argc) w.realm = argv[++i];
		else if (!strcmp(argv[i], "-M")) o.search = 0;
		else if (!strcmp(argv[i], "-R")) proxy_raw = 1;
		else if (!strcmp(argv[i], "-u") || !strcmp(argv[i], "-k")) print = argv[i][1];
		else if (!strcmp(argv[i], "-x") && i + 1 < argc) xmpp = estrdup(argv[++i]);
		else if (!strcmp(argv[i], "--xmpp") && i + 1 < argc) return xmpp_serve(argv[i+1]);
		else if (!strcmp(argv[i], "--mcp") && i + 1 < argc) return mcp_serve(argv[i+1]);
		// from talk_start()
		else if (!strcmp(argv[i], "--worker") && i + 1 < argc) {
			worker = 1;
			if (*argv[++i]) o.resume = argv[i];
		} else break;
	}
	own = i;
	if (w.port < 1 || w.port > 65535) FATAL("-p needs a port");
	if (strpbrk(w.realm, "\"\\\r\n")) FATAL("this realm cannot be used: %s", w.realm);
	o.state = state = engine_state_dir();
	if (o.logdir) engine_make_dirs(o.logdir);
	if (worker) {
		i = worker_run(&o, argv + own);
		free(state);
		return i;
	}

	w.key = read_key(state);
	w.cookie = easprintf("noeweb_%d", w.port);
	if (print) {
		if (print == 'k') printf("%s\n", w.key);
		else printf("http://127.0.0.1:%d/?key=%s\n", w.port, w.key);
		free(w.key);
		free(w.cookie);
		free(state);
		return 0;
	}
	// the workers have another directory, there these must still be right
	if (!(self = realpath("/proc/self/exe", NULL))) FATAL_errno("finding myself");
	if (!(w.logdir = realpath(o.logdir?o.logdir:state, NULL))) FATAL_errno("%s", o.logdir);
	talk_exec = self;
	talk_changed = on_changed;
	talk_event = chat_event;
	talk_args = ecalloc(argc + 8, sizeof(*talk_args));
	i = 0;
	talk_args[i++] = "-L";
	talk_args[i++] = (char*)w.logdir;
	talk_args[i++] = "-n";
	talk_args[i++] = strchr(o.noeta, '/')?realpath(o.noeta, NULL):(char*)o.noeta;
	if (!talk_args[i-1]) FATAL_errno("%s", o.noeta);
	if (!o.search) talk_args[i++] = "-M";
	if (proxy_raw) talk_args[i++] = "-R";
	while (own < argc) talk_args[i++] = argv[own++];

	http_on_head = on_head;
	http_on_request = on_request;
	http_on_close = talk_unwatch;
	http_init(w.port);
	if (pipe2(sigpipe, O_CLOEXEC|O_NONBLOCK)) FATAL_errno("pipe2()");
	signal(SIGPIPE, SIG_IGN);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	// not in the journal of systemd
	if (isatty(STDOUT_FILENO)) printf("http://127.0.0.1:%d/?key=%s\n", w.port, w.key);
	else printf("listening on 127.0.0.1:%d, see %s -u\n", w.port, exec_name);
	fflush(stdout);

	if (!xmpp) xmpp = xmpp_config_path();
	else if (access(xmpp, R_OK)) FATAL_errno("%s", xmpp);
	chat_init(xmpp, state, w.logdir);
	free(xmpp);

	loop(idle);
	talk_free();
	chat_free();
	http_free();
	if (strchr(o.noeta, '/')) free(talk_args[3]);
	free(talk_args);
	free((char*)w.logdir);
	free(w.key);
	free(w.cookie);
	free(self);
	free(state);

	return 0;
}
