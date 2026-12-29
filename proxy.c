/* proxy.c - HTTP proxy between noeta and the model, logs everything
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
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <jansson.h>
#include "verbose.h"
#include "buf.h"
#include "proxy.h"
#include "sse.h"

#define MAX_HEADER	65536
#define RATE_TIME	3	// seconds, the speed is the average of this
#define MAX_BODY	(256*1024*1024)
#define MIN_IMAGE	4096	// characters, shorter ones stay in the log

int proxy_raw = 0;

/* one connection serves one request, that keeps it simple */
typedef struct conn_s {
	struct conn_s *next;
	int fd, dead;
	buf_t in, out;
	size_t body, body_len;	// offset in in.data and length of the request body
	int complete;		// the request is read, curl is (or was) busy with it
	int head_sent, finished;
	unsigned long n;
	struct timespec start;
	struct timespec progress;	// the last time that something happened
	curl_off_t sent;
	CURL *easy;
	struct curl_slist *headers;
	json_t *resp_headers;
	buf_t resp;
} conn_t;

static struct {
	int fd;
	char *url, *origin, *secret, *logfile;
	const char *log_error;
	char *trouble;
	FILE *log;
	unsigned long n;
	CURLM *multi;
	conn_t *conns;
	int direct, failed;
	struct {
		unsigned long long hash;
		size_t len;
		unsigned long n;	// the request that has it
	} *images;		// in the log
	size_t nimages;
	struct {
		time_t sec;
		size_t in, out;
	} traffic[RATE_TIME + 1];	// per second
} p = { .fd = -1 };

static char *now_str(void) {
	struct timespec ts;
	struct tm tm;
	char s[32], z[8];

	clock_gettime(CLOCK_REALTIME, &ts);
	localtime_r(&ts.tv_sec, &tm);
	strftime(s, sizeof(s), "%Y-%m-%dT%H:%M:%S", &tm);
	strftime(z, sizeof(z), "%z", &tm);

	return easprintf("%s.%03ld%s", s, ts.tv_nsec/1000000, z);
}

static double seconds_since(const struct timespec *start) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec - start->tv_sec) + (ts.tv_nsec - start->tv_nsec)/1e9;
}

/* something was received or sent */
static void count(conn_t *c, size_t in, size_t out) {
	int i;

	clock_gettime(CLOCK_MONOTONIC, &c->progress);
	i = c->progress.tv_sec%(RATE_TIME + 1);
	if (p.traffic[i].sec != c->progress.tv_sec) {
		p.traffic[i].sec = c->progress.tv_sec;
		p.traffic[i].in = p.traffic[i].out = 0;
	}
	p.traffic[i].in += in;
	p.traffic[i].out += out;
}

static void count_sent(conn_t *c) {
	curl_off_t sent = 0;

	curl_easy_getinfo(c->easy, CURLINFO_SIZE_UPLOAD_T, &sent);
	if (sent > c->sent) count(c, 0, sent - c->sent);
	c->sent = sent;
}

static net_state_t conn_state(const conn_t *c) {
	curl_off_t ready = 0;

	if (c->resp.len) return NET_RECEIVING;
	curl_easy_getinfo(c->easy, CURLINFO_PRETRANSFER_TIME_T, &ready);
	if (!ready) return NET_CONNECTING;

	return (size_t)c->sent < c->body_len?NET_SENDING:NET_WAITING;
}

void proxy_net(net_t *net) {
	struct timespec ts;
	double seconds;

	memset(net, 0, sizeof(*net));
	net->failed = p.failed;
	// the newest connection is the first one
	for (conn_t *c = p.conns; c; c = c->next) {
		if (!c->easy || c->finished) continue;
		if (net->active++) continue;
		net->state = conn_state(c);
		net->silence = seconds_since(&c->progress);
	}

	clock_gettime(CLOCK_MONOTONIC, &ts);
	seconds = RATE_TIME + ts.tv_nsec/1e9;
	for (int i = 0; i <= RATE_TIME; i++) {
		if (ts.tv_sec - p.traffic[i].sec > RATE_TIME) continue;
		net->in += p.traffic[i].in/seconds;
		net->out += p.traffic[i].out/seconds;
	}
}

/* the log must be valid UTF-8, bytes that are not are replaced by '?' */
static json_t *json_text(const char *s, size_t len) {
	json_t *j = json_stringn(len?s:"", len);

	if (!j) {
		char *copy = ecalloc(len + 1, 1);
		for (size_t i = 0; i < len; i++) copy[i] = (s[i]&0x80)?'?':s[i];
		j = json_stringn(copy, len);
		free(copy);
	}

	return j;
}

/* raw is appended as the value of "body", exactly as it was sent,
 * takes ownership of j */
static void log_line(json_t *j, const char *raw, size_t raw_len) {
	char *s = json_dumps(j, JSON_COMPACT);

	json_decref(j);
	if (!s) FATAL("not enough memory to write the log");
	if (raw) {
		fwrite(s, 1, strlen(s) - 1, p.log);
		fputs(",\"body\":", p.log);
		// newlines in valid JSON are whitespace, they would split our line
		for (size_t i = 0; i < raw_len; i++)
			putc((raw[i] == '\n' || raw[i] == '\r')?' ':raw[i], p.log);
		fputs("}\n", p.log);
	} else fprintf(p.log, "%s\n", s);
	free(s);
	if (fflush(p.log) || ferror(p.log)) {
		if (!p.log_error) p.log_error = strerror(errno);
		clearerr(p.log);
	}
}

static json_t *log_new(const char *type) {
	char *t = now_str();
	json_t *j = json_pack("{ss,ss}", "time", t, "type", type);

	if (!j) FATAL("not enough memory to write the log");
	free(t);

	return j;
}

void proxy_log_note(const char *type, const char *key, const char *value) {
	json_t *j = log_new(type);

	json_object_set_new(j, key, json_text(value, strlen(value)));
	log_line(j, NULL, 0);
}

void proxy_log_session(const char *id, const char *cwd) {
	json_t *j = log_new("session");

	json_object_set_new(j, "session_id", json_text(id, strlen(id)));
	json_object_set_new(j, "cwd", json_text(cwd, strlen(cwd)));
	log_line(j, NULL, 0);
}

static int is_secret(const char *name) {
	static const char *words[] = { "auth", "key", "token", "secret", "cookie", NULL };

	for (const char **w = words; *w; w++) if (strcasestr(name, *w)) return 1;

	return 0;
}

/* Every request has the whole conversation, with the images. Those are large, so
 * after the first time we only tell where to find it. Returns the new length */
static size_t shorten_images(const char *s, size_t len, unsigned long n, buf_t *out) {
	const char *end = s + len, *done = s, *q = s;

	while ((q = memchr(q, '"', end - q))) {
		const char *start = ++q, *mark;
		unsigned long long hash = 14695981039346656037ULL;
		size_t i;
		// a data URL, or only the data
		if (end - q > 100 && !memcmp(q, "data:image/", 11) && (mark = memmem(q, 100, ";base64,", 8)))
			start = mark + 8;
		for (q = start; q < end && (isalnum((unsigned char)*q) || *q == '+' || *q == '/'); q++)
			hash = (hash^(unsigned char)*q)*1099511628211ULL;
		while (q < end && *q == '=') q++;
		if (q - start < MIN_IMAGE || q == end || *q != '"') continue;
		for (i = 0; i < p.nimages; i++)
			if (p.images[i].hash == hash && p.images[i].len == (size_t)(q - start)) break;
		if (i == p.nimages) {
			if (!(p.images = realloc(p.images, (i + 1)*sizeof(*p.images))))
				FATAL("not enough memory for the log");
			p.images[p.nimages].hash = hash;
			p.images[p.nimages].len = q - start;
			p.images[p.nimages++].n = n;
		}
		// it can be there twice in the same request
		if (p.images[i].n == n) continue;
		buf_add(out, done, start - done);
		buf_printf(out, "(%zu bytes, as in request %lu)", p.images[i].len, p.images[i].n);
		done = q;
	}
	if (done != s) buf_add(out, done, end - done);

	return out->len;
}

static void log_request(conn_t *c, const char *method, const char *url, json_t *headers) {
	const char *body = c->in.data + c->body;
	json_t *j = log_new("request"), *parsed;

	json_object_set_new(j, "n", json_integer(c->n));
	json_object_set_new(j, "method", json_string(method));
	json_object_set_new(j, "url", json_text(url, strlen(url)));
	json_object_set_new(j, "headers", headers);
	parsed = json_loadb(body, c->body_len, JSON_DECODE_ANY|JSON_ALLOW_NUL, NULL);
	if (parsed) {
		buf_t shorter = { 0 };
		if (!proxy_raw && shorten_images(body, c->body_len, c->n, &shorter))
			log_line(j, shorter.data, shorter.len);
		else log_line(j, body, c->body_len);
		buf_free(&shorter);
	} else {
		json_object_set_new(j, "body", json_text(body, c->body_len));
		log_line(j, NULL, 0);
	}
	json_decref(parsed);
}

static void log_response(conn_t *c, const char *error) {
	json_t *j = log_new("response"), *reply = NULL;
	long status = 0;

	curl_easy_getinfo(c->easy, CURLINFO_RESPONSE_CODE, &status);
	json_object_set_new(j, "n", json_integer(c->n));
	json_object_set_new(j, "status", json_integer(status));
	json_object_set_new(j, "seconds", json_real(((long)(seconds_since(&c->start)*1000))/1000.0));
	if (error) json_object_set_new(j, "error", json_string(error));
	json_object_set(j, "headers", c->resp_headers);
	if (!proxy_raw && c->resp.len) reply = sse_assemble(c->resp.data, c->resp.len);
	json_object_set_new(j, "body", reply?reply:json_text(c->resp.data, c->resp.len));
	log_line(j, NULL, 0);
}

static void reply_error(conn_t *c, int status, const char *msg) {
	json_t *j = json_pack("{ss,s{ss,ss}}", "type", "error", "error",
			"type", "api_error", "message", msg);
	char *s = json_dumps(j, JSON_COMPACT);

	json_decref(j);
	buf_printf(&c->out, "HTTP/1.1 %d Error\r\nContent-Type: application/json\r\n"
			"Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
			status, s?strlen(s):0, s?s:"");
	free(s);
	c->complete = c->finished = 1;
}

/* called once per header line, also for the blocks of 1xx responses and
 * of a CONNECT to a proxy; only the last block counts */
static size_t on_header(char *data, size_t size, size_t nmemb, void *arg) {
	conn_t *c = arg;
	size_t len = size*nmemb, n = len;
	char *colon;

	count(c, len, 0);
	while (n && isspace((unsigned char)data[n-1])) n--;
	if (n >= 5 && !strncmp(data, "HTTP/", 5)) json_array_clear(c->resp_headers);
	else if ((colon = memchr(data, ':', n))) {
		char *value = colon + 1;
		while (value < data + n && isspace((unsigned char)*value)) value++;
		json_array_append_new(c->resp_headers, json_pack("[oo]",
				json_text(data, colon - data), json_text(value, data + n - value)));
	}

	return len;
}

static void send_head(conn_t *c) {
	long status = 502;
	size_t i;
	json_t *h;

	if (c->head_sent) return;
	c->head_sent = 1;
	curl_easy_getinfo(c->easy, CURLINFO_RESPONSE_CODE, &status);
	buf_printf(&c->out, "HTTP/1.1 %ld Upstream\r\n", status);
	json_array_foreach(c->resp_headers, i, h) {
		const char *name = json_string_value(json_array_get(h, 0));
		if (!strcasecmp(name, "connection") || !strcasecmp(name, "keep-alive") ||
				!strcasecmp(name, "transfer-encoding") ||
				!strcasecmp(name, "content-length")) continue;
		buf_printf(&c->out, "%s: %s\r\n", name, json_string_value(json_array_get(h, 1)));
	}
	// chunked, so that noeta notices if a response is cut short
	buf_printf(&c->out, "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
}

static size_t on_body(char *data, size_t size, size_t nmemb, void *arg) {
	conn_t *c = arg;
	size_t len = size*nmemb;

	if (!len) return 0;
	count(c, len, 0);
	send_head(c);
	buf_add(&c->resp, data, len);
	buf_printf(&c->out, "%zx\r\n", len);
	buf_add(&c->out, data, len);
	buf_add(&c->out, "\r\n", 2);
	if (buf_write(&c->out, c->fd)) c->dead = 1;

	return len;
}

static void setup_easy(conn_t *c, const char *method, const char *url) {
	c->easy = curl_easy_init();
	if (!c->easy) FATAL("curl_easy_init()");
	curl_easy_setopt(c->easy, CURLOPT_URL, url);
	curl_easy_setopt(c->easy, CURLOPT_PRIVATE, c);
	curl_easy_setopt(c->easy, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c->easy, CURLOPT_CONNECTTIMEOUT, 30L);
	curl_easy_setopt(c->easy, CURLOPT_PROTOCOLS_STR, "http,https");
	curl_easy_setopt(c->easy, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
	curl_easy_setopt(c->easy, CURLOPT_HTTPHEADER, c->headers);
	curl_easy_setopt(c->easy, CURLOPT_HEADERFUNCTION, on_header);
	curl_easy_setopt(c->easy, CURLOPT_HEADERDATA, c);
	curl_easy_setopt(c->easy, CURLOPT_WRITEFUNCTION, on_body);
	curl_easy_setopt(c->easy, CURLOPT_WRITEDATA, c);
	if (!strcmp(method, "POST")) {
		curl_easy_setopt(c->easy, CURLOPT_POST, 1L);
		curl_easy_setopt(c->easy, CURLOPT_POSTFIELDS, c->in.data + c->body);
		curl_easy_setopt(c->easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)c->body_len);
	}
	if (p.direct) curl_easy_setopt(c->easy, CURLOPT_PROXY, "");
	if (getenv("SSL_CERT_FILE"))
		curl_easy_setopt(c->easy, CURLOPT_CAINFO, getenv("SSL_CERT_FILE"));
}

static void start_request(conn_t *c, char *head) {
	char *save, *line, *method, *path, *url;
	json_t *headers = json_array();
	size_t secret_len = strlen(p.secret);

	line = strtok_r(head, "\r\n", &save);
	method = line;
	path = strchr(line, ' ');
	*path++ = '\0';		// read_request() checked this
	path[strcspn(path, " ")] = '\0';

	while ((line = strtok_r(NULL, "\r\n", &save))) {
		char *value = strchr(line, ':'), *h;
		if (!value) continue;
		*value++ = '\0';
		value += strspn(value, " \t");
		json_array_append_new(headers, json_pack("[so]", line, is_secret(line)?
				json_string("(hidden)"):json_text(value, strlen(value))));
		// without Accept-Encoding we get a response that we can log
		if (!strcasecmp(line, "host") || !strcasecmp(line, "connection") ||
				!strcasecmp(line, "content-length") ||
				!strcasecmp(line, "accept-encoding")) continue;
		h = *value?easprintf("%s: %s", line, value):easprintf("%s;", line);
		c->headers = curl_slist_append(c->headers, h);
		free(h);
	}
	c->headers = curl_slist_append(c->headers, "Expect:");

	url = easprintf("%s%s", p.origin, path + secret_len);
	c->n = ++p.n;
	c->complete = 1;
	c->resp_headers = json_array();
	clock_gettime(CLOCK_MONOTONIC, &c->start);
	c->progress = c->start;
	log_request(c, method, url, headers);
	setup_easy(c, method, url);
	curl_multi_add_handle(p.multi, c->easy);
	free(url);
}

static void read_request(conn_t *c) {
	char *end, *head, *s, *sp;
	size_t head_len, secret_len = strlen(p.secret);

	if (!(end = memmem(c->in.data, c->in.len, "\r\n\r\n", 4))) {
		if (c->in.len > MAX_HEADER) c->dead = 1;
		return;
	}
	head_len = end - c->in.data;
	head = ecalloc(head_len + 1, 1);
	memcpy(head, c->in.data, head_len);
	c->body = head_len + 4;

	if ((s = strcasestr(head, "\r\nContent-Length:"))) {
		c->body_len = strtoul(s + 17, NULL, 10);
		if (c->body_len > MAX_BODY) {
			reply_error(c, 413, "noetty: request too large");
			goto out;
		}
	}
	if (!(sp = strchr(head, ' ')) || strncmp(sp + 1, p.secret, secret_len) ||
			sp[1+secret_len] != '/') {
		reply_error(c, 404, "noetty: not found");
	} else if ((strncmp(head, "POST ", 5) && strncmp(head, "GET ", 4)) ||
			strcasestr(head, "\r\nTransfer-Encoding:")) {
		reply_error(c, 501, "noetty: only GET, and POST with a Content-Length");
	} else if (c->in.len - c->body >= c->body_len) start_request(c, head);
out:
	free(head);
}

static void finish_request(conn_t *c, CURLcode res) {
	long status = 0;

	curl_easy_getinfo(c->easy, CURLINFO_RESPONSE_CODE, &status);
	p.failed = res != CURLE_OK || status >= 400;
	if (p.failed) {
		free(p.trouble);
		p.trouble = res != CURLE_OK?
			easprintf("%s: %s", p.origin, curl_easy_strerror(res)):
			easprintf("%s: HTTP status %ld: %.300s", p.origin, status,
					c->resp.len?c->resp.data:"");
	}
	if (res == CURLE_OK) {
		send_head(c);
		buf_add(&c->out, "0\r\n\r\n", 5);
		log_response(c, NULL);
	} else {
		log_response(c, curl_easy_strerror(res));
		if (!c->head_sent) {
			char *msg = easprintf("noetty: %s: %s", p.origin, curl_easy_strerror(res));
			reply_error(c, 502, msg);
			free(msg);
		}
	}
	c->finished = 1;
}

static void conn_free(conn_t *c) {
	if (c->easy) {
		// noeta went away (interrupted?), log what we have
		if (!c->finished) log_response(c, "aborted");
		curl_multi_remove_handle(p.multi, c->easy);
		curl_easy_cleanup(c->easy);
	}
	curl_slist_free_all(c->headers);
	json_decref(c->resp_headers);
	buf_free(&c->in);
	buf_free(&c->out);
	buf_free(&c->resp);
	close(c->fd);
	free(c);
}

static void conn_work(conn_t *c, short revents) {
	if (revents & CURL_WAIT_POLLIN) {
		if (!c->complete) {
			ssize_t ret = buf_read(&c->in, c->fd);
			if (!ret || (ret < 0 && errno != EAGAIN)) c->dead = 1;
			else read_request(c);
		} else {
			char scratch[256];
			ssize_t ret = read(c->fd, scratch, sizeof(scratch));
			if (!ret || (ret < 0 && errno != EAGAIN && errno != EINTR)) c->dead = 1;
		}
	}
	if (buf_write(&c->out, c->fd)) c->dead = 1;
	if (c->finished && c->out.pos == c->out.len) c->dead = 1;
}

static void accept_conn(void) {
	conn_t *c;
	int fd = accept4(p.fd, NULL, NULL, SOCK_CLOEXEC|SOCK_NONBLOCK);

	if (fd < 0) return;
	c = ecalloc(1, sizeof(*c));
	c->fd = fd;
	c->next = p.conns;
	p.conns = c;
}

void proxy_poll(struct curl_waitfd *fds, unsigned int n, int timeout) {
	struct curl_waitfd *w;
	unsigned int i = n + 1;
	int running, left;
	conn_t *c, **cp;
	CURLMsg *msg;

	for (c = p.conns; c; c = c->next) i++;
	w = ecalloc(i, sizeof(*w));
	memcpy(w, fds, n*sizeof(*w));
	w[n].fd = p.fd;
	w[n].events = CURL_WAIT_POLLIN;
	for (c = p.conns, i = n + 1; c; c = c->next, i++) {
		w[i].fd = c->fd;
		w[i].events = CURL_WAIT_POLLIN | ((c->out.pos < c->out.len)?CURL_WAIT_POLLOUT:0);
	}
	curl_multi_poll(p.multi, w, i, timeout, NULL);
	memcpy(fds, w, n*sizeof(*w));

	for (c = p.conns, i = n + 1; c; c = c->next, i++) conn_work(c, w[i].revents);
	if (w[n].revents & CURL_WAIT_POLLIN) accept_conn();
	free(w);

	curl_multi_perform(p.multi, &running);
	for (c = p.conns; c; c = c->next) if (c->easy && !c->finished) count_sent(c);
	while ((msg = curl_multi_info_read(p.multi, &left))) {
		if (msg->msg != CURLMSG_DONE) continue;
		curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &c);
		finish_request(c, msg->data.result);
		conn_work(c, 0);
	}

	for (cp = &p.conns; (c = *cp);) {
		if (c->dead) {
			*cp = c->next;
			conn_free(c);
		} else cp = &c->next;
	}
}

static void listen_local(const char *path) {
	struct sockaddr_in sa = { .sin_family = AF_INET };
	socklen_t len = sizeof(sa);
	unsigned char r[16];
	char hex[33];

	// other users of this machine can connect too, but do not know this
	if (getrandom(r, sizeof(r), 0) != sizeof(r)) FATAL_errno("getrandom()");
	for (int i = 0; i < 16; i++) sprintf(hex + 2*i, "%02x", r[i]);
	p.secret = easprintf("/%s", hex);

	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if ((p.fd = socket(AF_INET, SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK, 0)) < 0)
		FATAL_errno("socket()");
	if (bind(p.fd, (struct sockaddr*)&sa, sizeof(sa)) || listen(p.fd, 16) ||
			getsockname(p.fd, (struct sockaddr*)&sa, &len))
		FATAL_errno("listening on 127.0.0.1");
	p.url = easprintf("http://127.0.0.1:%d%s%s", ntohs(sa.sin_port), p.secret, path);
}

void proxy_init(const char *upstream, const char *logdir) {
	CURLU *u = curl_url();
	char *scheme, *host, *port = NULL, *path, stamp[32];
	time_t t = time(NULL);
	struct tm tm;
	int fd;

	if (curl_global_init(CURL_GLOBAL_DEFAULT)) FATAL("curl_global_init()");
	if (curl_url_set(u, CURLUPART_URL, upstream, 0) ||
			curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) ||
			curl_url_get(u, CURLUPART_HOST, &host, 0) ||
			curl_url_get(u, CURLUPART_PATH, &path, 0) ||
			(strcmp(scheme, "http") && strcmp(scheme, "https")))
		FATAL("the base URL %s is not a http(s) URL", upstream);
	curl_url_get(u, CURLUPART_PORT, &port, 0);
	p.origin = easprintf("%s://%s%s%s", scheme, host, port?":":"", port?port:"");
	p.direct = !strcmp(host, "127.0.0.1") || !strcmp(host, "localhost") || !strcmp(host, "[::1]");
	if (*path && path[strlen(path)-1] == '/') path[strlen(path)-1] = '\0';
	listen_local(path);
	curl_free(scheme);
	curl_free(host);
	curl_free(port);
	curl_free(path);
	curl_url_cleanup(u);

	localtime_r(&t, &tm);
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
	p.logfile = easprintf("%s/%s-XXXXXX.jsonl", logdir, stamp);
	// mode 0600, the conversation is nobody else's business
	if ((fd = mkostemps(p.logfile, 6, O_CLOEXEC)) < 0) FATAL_errno("creating %s", p.logfile);
	if (!(p.log = fdopen(fd, "w"))) FATAL_errno("fdopen()");

	if (!(p.multi = curl_multi_init())) FATAL("curl_multi_init()");
}

const char *proxy_url(void) {
	return p.url;
}

const char *proxy_origin(void) {
	return p.origin;
}

const char *proxy_logfile(void) {
	return p.logfile;
}

unsigned long proxy_requests(void) {
	return p.n;
}

const char *proxy_log_error(void) {
	return p.log_error;
}

char *proxy_trouble(void) {
	char *s = p.trouble;

	p.trouble = NULL;
	return s;
}

void proxy_free(void) {
	conn_t *c;

	while ((c = p.conns)) {
		p.conns = c->next;
		conn_free(c);
	}
	curl_multi_cleanup(p.multi);
	curl_global_cleanup();
	fclose(p.log);
	close(p.fd);
	free(p.url);
	free(p.origin);
	free(p.secret);
	free(p.images);
	free(p.logfile);
	free(p.trouble);
}
