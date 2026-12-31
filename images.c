/* images.c - images that go with a prompt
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
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <readline/tilde.h>
#include "verbose.h"
#include "buf.h"
#include "images.h"
#include "ui.h"

#define MAX_IMAGE	(32<<20)	// bytes, noeta makes it smaller; it reads at most 64 MB per line
#define MAX_KEEP	8		// images, for a prompt that is sent again
#define MAX_WAIT	5		// seconds, for the clipboard

static struct {
	int n;			// of the last one
	struct {
		int n;
		const char *type;
		char *base64;
		size_t len;
	} list[MAX_KEEP];
} images;

/* the type according to the first bytes, or NULL */
static const char *image_type(const char *s, size_t len) {
	if (len >= 8 && !memcmp(s, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
	if (len >= 3 && !memcmp(s, "\xff\xd8\xff", 3)) return "image/jpeg";
	if (len >= 6 && (!memcmp(s, "GIF87a", 6) || !memcmp(s, "GIF89a", 6))) return "image/gif";
	if (len >= 12 && !memcmp(s, "RIFF", 4) && !memcmp(s + 8, "WEBP", 4)) return "image/webp";

	return NULL;
}

static char *base64(const char *data, size_t len, size_t *out_len) {
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const unsigned char *s = (const unsigned char*)data;
	char *out = ecalloc((len + 2)/3*4 + 1, 1), *o = out;

	for (; len; s += 3) {
		size_t n = len < 3?len:3;
		unsigned int v = s[0]<<16 | (n > 1?s[1]<<8:0) | (n > 2?s[2]:0);
		*o++ = digits[v>>18];
		*o++ = digits[(v>>12)&63];
		*o++ = n > 1?digits[(v>>6)&63]:'=';
		*o++ = n > 2?digits[v&63]:'=';
		len -= n;
	}
	*out_len = o - out;

	return out;
}

static int add(const buf_t *b, const char *name) {
	const char *type = image_type(b->data, b->len);
	int i;

	ui_newline();
	if (!type) {
		ui_printf(RED, "%s is not a PNG, JPEG, GIF or WebP image\n", name);
		return 0;
	}
	i = images.n++%MAX_KEEP;
	free(images.list[i].base64);
	images.list[i].n = images.n;
	images.list[i].type = type;
	images.list[i].base64 = base64(b->data, b->len, &images.list[i].len);
	ui_printf(DIM, "image #%d: %s, %s, %zu kB\n", images.n, name, type + 6, (b->len + 1023)/1024);

	return images.n;
}

int images_add_file(const char *path) {
	char *name = tilde_expand(path);
	buf_t b = { 0 };
	struct stat s;
	ssize_t n = -1;
	int ret = 0, fd = open(name, O_RDONLY|O_NONBLOCK|O_CLOEXEC);

	if (fd >= 0 && !fstat(fd, &s) && !S_ISREG(s.st_mode)) errno = S_ISDIR(s.st_mode)?EISDIR:EINVAL;
	else if (fd >= 0) while ((n = buf_read(&b, fd)) > 0 && b.len <= MAX_IMAGE);
	if (n < 0) {
		ui_newline();
		ui_printf(RED, "%s: %s\n", name, strerror(errno));
	} else if (b.len > MAX_IMAGE) {
		ui_newline();
		ui_printf(RED, "%s is larger than %d MB\n", name, MAX_IMAGE>>20);
	} else ret = add(&b, name);
	if (fd >= 0) close(fd);
	buf_free(&b);
	free(name);

	return ret;
}

static double now(void) {
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);

	return t.tv_sec + t.tv_nsec/1e9;
}

/* the output of a command, returns 0 if it did not work */
static int run(const char *const *argv, buf_t *b) {
	double end = now() + MAX_WAIT;
	int fds[2], status, left, ok = 0;
	pid_t pid;

	if (pipe2(fds, O_CLOEXEC)) return 0;
	if (!(pid = fork())) {
		int null = open("/dev/null", O_RDWR);
		sigset_t none;
		sigemptyset(&none);
		sigprocmask(SIG_SETMASK, &none, NULL);
		signal(SIGPIPE, SIG_DFL);
		dup2(null, 0);
		dup2(fds[1], 1);
		dup2(null, 2);
		execvp(argv[0], (char**)argv);
		_exit(127);
	}
	close(fds[1]);
	while (pid > 0 && b->len <= MAX_IMAGE && (left = (end - now())*1000) > 0) {
		struct pollfd p = { .fd = fds[0], .events = POLLIN };
		ssize_t n;
		if (poll(&p, 1, left) <= 0) continue;
		if ((n = buf_read(b, fds[0])) > 0 || (n < 0 && errno == EINTR)) continue;
		ok = !n;
		break;
	}
	close(fds[0]);
	if (pid < 0) return 0;
	if (!ok) kill(pid, SIGKILL);
	while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return 0;

	return ok && WIFEXITED(status) && !WEXITSTATUS(status) && b->len;
}

int images_add_clipboard(void) {
	static const char *const commands[][8] = {
		{ "wl-paste", "--type", "image/png", NULL },
		{ "xclip", "-selection", "clipboard", "-t", "image/png", "-o", NULL },
		{ "pngpaste", "-", NULL },
	};

	for (size_t i = 0; i < sizeof(commands)/sizeof(commands[0]); i++) {
		buf_t b = { 0 };
		int n = run(commands[i], &b) && image_type(b.data, b.len)?add(&b, "clipboard"):0;
		buf_free(&b);
		if (n) return n;
	}
	ui_newline();
	ui_printf(RED, "there is no image on the clipboard, or no wl-paste (Wayland) or xclip (X11) "
			"to get it; /image FILE works too\n");

	return 0;
}

/* the next word, quoted in the way of a shell, or a file:// URL */
static char *next_path(const char **sp) {
	const char *s = *sp + strspn(*sp, " \t\r\n");
	char quote = 0, *path;
	buf_t b = { 0 };

	if (!*s) return NULL;
	buf_add(&b, "", 0);
	for (; *s && (quote || !strchr(" \t\r\n", *s)); s++) {
		if (quote?*s == quote:*s == '\'' || *s == '"') quote = quote?0:*s;
		else {
			if (*s == '\\' && quote != '\'' && s[1]) s++;
			buf_add(&b, s, 1);
		}
	}
	*sp = s;
	if (strncmp(b.data, "file://", 7)) return b.data;
	path = strchr(b.data + 7, '/');
	path = estrdup(path?path:"");
	buf_free(&b);
	for (char *in = path, *out = path; ; in++, out++) {
		unsigned int c;
		if (*in == '%' && isxdigit((unsigned char)in[1]) && isxdigit((unsigned char)in[2])) {
			sscanf(in + 1, "%2x", &c);
			*out = c;
			in += 2;
		} else *out = *in;
		if (!*in) break;
	}

	return path;
}

static int is_image_file(const char *path) {
	int fd = *path == '/'?open(path, O_RDONLY|O_NONBLOCK|O_CLOEXEC):-1;
	char start[16];
	ssize_t n = fd < 0?0:read(fd, start, sizeof(start));

	if (fd >= 0) close(fd);

	return n > 0 && image_type(start, n);
}

char *images_dropped(const char *text) {
	const char *s = text;
	buf_t b = { 0 };
	char *path;
	int n = 0;

	while ((path = next_path(&s))) {
		int ok = n++ < MAX_KEEP && is_image_file(path);
		free(path);
		if (!ok) return NULL;
	}
	for (s = text; n && (path = next_path(&s)); free(path)) {
		int i = images_add_file(path);
		if (i) buf_printf(&b, "[Image #%d] ", i);
	}

	return b.data;
}

void images_add_blocks(json_t *list, const char *text) {
	for (int i = images.n - MAX_KEEP; i < images.n; i++) {
		char name[32];
		int k = i < 0?0:i%MAX_KEEP;
		if (i < 0 || !images.list[k].base64) continue;
		snprintf(name, sizeof(name), "[Image #%d]", images.list[k].n);
		if (strstr(text, name)) json_array_append_new(list, json_pack("{ss,s{ss,ss,ss%}}",
				"type", "image", "source", "type", "base64", "media_type",
				images.list[k].type, "data", images.list[k].base64, images.list[k].len));
	}
}

json_t *images_block(const char *data, size_t len) {
	const char *type = image_type(data, len);
	char *s;
	json_t *j;
	size_t n;

	if (!type) return NULL;
	s = base64(data, len, &n);
	j = json_pack("{ss,s{ss,ss,ss%}}", "type", "image", "source", "type", "base64",
			"media_type", type, "data", s, n);
	free(s);

	return j;
}

void images_free(void) {
	for (int i = 0; i < MAX_KEEP; i++) free(images.list[i].base64);
	memset(&images, 0, sizeof(images));
}
