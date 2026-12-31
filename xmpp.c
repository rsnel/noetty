/* xmpp.c - the connection of noeweb with an XMPP server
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
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <jansson.h>
#include "verbose.h"
#include "buf.h"
#include "engine.h"
#include "images.h"
#include "xmpp.h"

/* the configuration, also without libstrophe */

char *xmpp_config_path(void) {
	const char *xdg = getenv("XDG_CONFIG_HOME");

	return (xdg && *xdg)?easprintf("%s/noeweb/xmpp.conf", xdg):
		easprintf("%s/.config/noeweb/xmpp.conf", getenv("HOME"));
}

static void lower(char *s) {
	for (; *s; s++) *s = tolower((unsigned char)*s);
}

/* user@server, nothing else */
static int is_bare_jid(const char *s) {
	const char *at = strchr(s, '@');

	return at && at > s && at[1] && !strpbrk(at + 1, "@/ ") && !strpbrk(s, " \t\"'<>&");
}

xmpp_config_t *xmpp_config_read(const char *path) {
	xmpp_config_t *c;
	char *line = NULL, *save, *s;
	size_t size = 0, n = 0;
	struct stat st;
	ssize_t len;
	int nr = 0;
	FILE *fp = fopen(path, "r");

	if (!fp) {
		if (errno != ENOENT) FATAL_errno("opening %s", path);
		return NULL;
	}
	if (fstat(fileno(fp), &st) || st.st_mode & 077)
		FATAL("%s has a password in it, others can read it: chmod 600 %s", path, path);
	c = ecalloc(1, sizeof(*c));
	c->web_rooms = 1;
	c->owners = ecalloc(1, sizeof(*c->owners));
	while ((len = getline(&line, &size, fp)) > 0) {
		char *name = line + strspn(line, " \t"), *value;
		nr++;
		while (len && isspace((unsigned char)line[len-1])) line[--len] = '\0';
		if (!*name || *name == '#') continue;
		if (!(value = strchr(name, '='))) FATAL("%s line %d: no =", path, nr);
		s = value++;
		while (s > name && isspace((unsigned char)s[-1])) s--;
		*s = '\0';
		value += strspn(value, " \t");
		if (!strcmp(name, "jid")) c->jid = estrdup(value);
		else if (!strcmp(name, "password")) c->password = estrdup(value);
		else if (!strcmp(name, "muc")) c->muc = estrdup(value);
		else if (!strcmp(name, "nick")) c->nick = estrdup(value);
		else if (!strcmp(name, "host")) c->host = estrdup(value);
		else if (!strcmp(name, "port")) c->port = atoi(value);
		else if (!strcmp(name, "cafile")) c->cafile = estrdup(value);
		else if (!strcmp(name, "insecure")) c->insecure = !strcmp(value, "yes");
		else if (!strcmp(name, "web_rooms")) c->web_rooms = strcmp(value, "no") != 0;
		else if (!strcmp(name, "owner")) {
			for (s = strtok_r(value, ", \t", &save); s; s = strtok_r(NULL, ", \t", &save)) {
				if (!is_bare_jid(s)) FATAL("%s line %d: %s is not like you@example.com", path, nr, s);
				if (!(c->owners = realloc(c->owners, (n + 2)*sizeof(*c->owners))))
					FATAL("not enough memory");
				c->owners[n] = estrdup(s);
				lower(c->owners[n++]);
				c->owners[n] = NULL;
			}
		} else FATAL("%s line %d: I do not know %s", path, nr, name);
	}
	free(line);
	fclose(fp);
	if (!c->jid || !is_bare_jid(c->jid)) FATAL("%s: jid must be like noeta@example.com", path);
	if (!c->password) FATAL("%s: there is no password", path);
	if (!n) FATAL("%s: there is no owner", path);
	lower(c->jid);
	for (char **o = c->owners; *o; o++) if (!strcmp(*o, c->jid))
		FATAL("%s: noeweb needs an account of its own, jid and owner are the same", path);
	if (!c->nick) c->nick = estrdup("noeta");
	if (c->insecure && (!c->host || (strcmp(c->host, "localhost") && strcmp(c->host, "127.0.0.1") &&
					strcmp(c->host, "::1"))))
		FATAL("%s: insecure is only possible with host = localhost", path);

	return c;
}

void xmpp_config_free(xmpp_config_t *c) {
	if (!c) return;
	for (char **o = c->owners; *o; o++) free(*o);
	free(c->owners);
	free(c->jid);
	free(c->password);
	free(c->muc);
	free(c->nick);
	free(c->host);
	free(c->cafile);
	free(c);
}

#ifndef HAVE_STROPHE

int xmpp_possible(void) {
	return 0;
}

int xmpp_serve(const char *config) {
	FATAL("this noeweb is compiled without libstrophe, it cannot use %s", config);
}

#else

#include <curl/curl.h>
#include <strophe.h>

#define PING_TIME	60	// seconds
#define MAX_RETRY	60	// seconds between two connections
#define BUSY_TIME	1	// seconds that we look often, TLS can have more for us
#define MAX_IMAGE	(32<<20)
#define IMAGE_TIME	60	// seconds to get an image

#define NS_MUC		"http://jabber.org/protocol/muc"
#define NS_USER		NS_MUC "#user"
#define NS_OWNER	NS_MUC "#owner"
#define NS_ADMIN	NS_MUC "#admin"
#define NS_ITEMS	"http://jabber.org/protocol/disco#items"
#define NS_INFO		"http://jabber.org/protocol/disco#info"
#define NS_STATES	"http://jabber.org/protocol/chatstates"
#define NS_PING		"urn:xmpp:ping"

static struct {
	xmpp_config_t *config;
	xmpp_ctx_t *ctx;
	xmpp_conn_t *conn;
	int fd;			// of the connection
	int online, gone, asked;	// asked: services that did not answer yet
	char *muc, *server;
	json_t *rooms;		// JID -> {name, subject, nick, who: {nick: bare JID}}
	time_t heard, pinged;
	double busy;
	buf_t in;
} x = { .fd = -1 };

static double now(void) {
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec/1e9;
}

static const char *str(const json_t *o, const char *key) {
	const char *s = json_string_value(json_object_get(o, key));
	return s?s:"";
}

// takes ownership of j
static void tell(json_t *j) {
	char *s = j?json_dumps(j, JSON_COMPACT):NULL;

	json_decref(j);
	if (s) puts(s);
	free(s);
	fflush(stdout);
}

static int is_owner(const char *bare) {
	for (char **o = x.config->owners; *o; o++) if (!strcmp(*o, bare)) return 1;

	return 0;
}

/* without the resource, in lower case; to be freed by the caller */
static char *bare_jid(const char *jid) {
	char *s = strndup(jid?jid:"", strcspn(jid?jid:"", "/"));

	lower(s);

	return s;
}

/* making stanzas */

static xmpp_stanza_t *new_child(xmpp_stanza_t *parent, const char *name, const char *ns) {
	xmpp_stanza_t *s = xmpp_stanza_new(x.ctx);

	xmpp_stanza_set_name(s, name);
	if (ns) xmpp_stanza_set_ns(s, ns);
	if (parent) {
		xmpp_stanza_add_child(parent, s);
		xmpp_stanza_release(s);	// parent has it
	}

	return s;
}

/* XML cannot have most control characters, one of those ends the connection */
static void add_text(xmpp_stanza_t *parent, const char *text) {
	xmpp_stanza_t *s = xmpp_stanza_new(x.ctx);
	char *clean = estrdup(text), *out = clean;

	for (const char *in = text; *in; in++) {
		unsigned char c = *in;
		// U+FFFE and U+FFFF
		if (c == 0xef && (unsigned char)in[1] == 0xbf && (unsigned char)in[2] >= 0xbe) in += 2;
		else if (c >= 0x20 || c == '\n' || c == '\t') *out++ = c;
	}
	*out = '\0';
	xmpp_stanza_set_text(s, clean);
	xmpp_stanza_add_child(parent, s);
	xmpp_stanza_release(s);
	free(clean);
}

// releases s
static void send_stanza(xmpp_stanza_t *s) {
	if (x.online) xmpp_send(x.conn, s);
	xmpp_stanza_release(s);
}

static xmpp_stanza_t *new_iq(const char *type, const char *to, xmpp_handler handler, void *arg) {
	char *id = xmpp_uuid_gen(x.ctx);
	xmpp_stanza_t *iq = xmpp_iq_new(x.ctx, type, id);

	if (to) xmpp_stanza_set_to(iq, to);
	if (handler) xmpp_id_handler_add(x.conn, handler, id, arg);
	xmpp_free(x.ctx, id);

	return iq;
}

static void add_field(xmpp_stanza_t *form, const char *var, const char *value) {
	xmpp_stanza_t *f = new_child(form, "field", NULL);

	xmpp_stanza_set_attribute(f, "var", var);
	if (!strcmp(var, "FORM_TYPE")) xmpp_stanza_set_type(f, "hidden");
	add_text(new_child(f, "value", NULL), value);
}

/* rooms */

/* a private group chat, in which everybody sees who the others are */
static void configure(const char *room, const json_t *r, xmpp_handler handler) {
	xmpp_stanza_t *iq = new_iq("set", room, handler, NULL), *form;

	form = new_child(new_child(iq, "query", NS_OWNER), "x", "jabber:x:data");
	xmpp_stanza_set_type(form, "submit");
	add_field(form, "FORM_TYPE", NS_MUC "#roomconfig");
	add_field(form, "muc#roomconfig_roomname", str(r, "name"));
	add_field(form, "muc#roomconfig_persistentroom", "1");
	add_field(form, "muc#roomconfig_publicroom", "0");
	add_field(form, "muc#roomconfig_membersonly", "1");
	add_field(form, "muc#roomconfig_whois", "anyone");
	add_field(form, "muc#roomconfig_changesubject", "0");
	add_field(form, "muc#roomconfig_allowinvites", "0");
	send_stanza(iq);
}

static void invite(const char *room) {
	const json_t *r = json_object_get(x.rooms, room);

	for (char **o = x.config->owners; *o; o++) {
		xmpp_stanza_t *m = xmpp_message_new(x.ctx, NULL, room, NULL), *i;
		i = new_child(new_child(m, "x", NS_USER), "invite", NULL);
		xmpp_stanza_set_to(i, *o);
		add_text(new_child(i, "reason", NULL), str(r, "name"));
		send_stanza(m);
	}
}

static int on_configured(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	const char *type = xmpp_stanza_get_type(stanza);
	char *room = bare_jid(xmpp_stanza_get_from(stanza));
	const json_t *r = json_object_get(x.rooms, room);
	xmpp_stanza_t *iq, *q, *m;

	if (!r) goto out;
	if (type && !strcmp(type, "error")) {
		// then it may be open for everybody, we do not want that
		tell(json_pack("{ss,ss,ss}", "type", "failed", "room", room, "text",
					"the server does not let us make this a private room"));
		json_object_del(x.rooms, room);
		goto out;
	}
	iq = new_iq("set", room, NULL, NULL);
	q = new_child(iq, "query", NS_ADMIN);
	for (char **o = x.config->owners; *o; o++) {
		xmpp_stanza_t *i = new_child(q, "item", NULL);
		xmpp_stanza_set_attribute(i, "affiliation", "owner");
		xmpp_stanza_set_attribute(i, "jid", *o);
	}
	send_stanza(iq);
	m = xmpp_message_new(x.ctx, "groupchat", room, NULL);
	add_text(new_child(m, "subject", NULL), str(r, "subject"));
	send_stanza(m);
	invite(room);
	tell(json_pack("{ss,ss,sb}", "type", "joined", "room", room, "created", 1));
out:
	free(room);

	return 0;
}

static void join(const char *room) {
	const json_t *r = json_object_get(x.rooms, room);
	char *to = easprintf("%s/%s", room, str(r, "nick"));
	xmpp_stanza_t *p = xmpp_presence_new(x.ctx), *m, *h;

	xmpp_stanza_set_to(p, to);
	m = new_child(p, "x", NS_MUC);
	h = new_child(m, "history", NULL);
	// what was said when we were not there is not for us
	xmpp_stanza_set_attribute(h, "maxstanzas", "0");
	send_stanza(p);
	free(to);
}

static int has_status(xmpp_stanza_t *mucuser, const char *code) {
	for (xmpp_stanza_t *s = mucuser?xmpp_stanza_get_children(mucuser):NULL; s; s = xmpp_stanza_get_next(s)) {
		const char *name = xmpp_stanza_get_name(s), *c;
		if (!name || strcmp(name, "status")) continue;
		if ((c = xmpp_stanza_get_attribute(s, "code")) && !strcmp(c, code)) return 1;
	}

	return 0;
}

static int on_presence(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	const char *from = xmpp_stanza_get_from(stanza), *type = xmpp_stanza_get_type(stanza), *nick, *jid;
	xmpp_stanza_t *user = xmpp_stanza_get_child_by_name_and_ns(stanza, "x", NS_USER), *item;
	char *bare = bare_jid(from);
	json_t *r = json_object_get(x.rooms, bare), *who;

	x.heard = time(NULL);
	if (type && !strcmp(type, "subscribe") && is_owner(bare)) {
		xmpp_stanza_t *p = xmpp_presence_new(x.ctx);
		xmpp_stanza_set_type(p, "subscribed");
		xmpp_stanza_set_to(p, bare);
		send_stanza(p);
	}
	nick = from?strchr(from, '/'):NULL;
	if (!r || !nick) goto out;
	nick++;
	who = json_object_get(r, "who");
	if (type && !strcmp(type, "error")) {
		xmpp_stanza_t *error = xmpp_stanza_get_child_by_name(stanza, "error");
		if (error && xmpp_stanza_get_child_by_name(error, "conflict") && strlen(str(r, "nick")) < 60) {
			char *other = easprintf("%s_", str(r, "nick"));
			json_object_set_new(r, "nick", json_string(other));
			free(other);
			join(bare);
		} else {
			xmpp_stanza_t *text = error?xmpp_stanza_get_child_by_name(error, "text"):NULL;
			char *s = text?xmpp_stanza_get_text(text):NULL;
			xmpp_stanza_t *why = error?xmpp_stanza_get_children(error):NULL;
			const char *name = why?xmpp_stanza_get_name(why):NULL;
			tell(json_pack("{ss,ss,ss}", "type", "failed", "room", bare, "text", s?s:name?name:"error"));
			if (s) xmpp_free(x.ctx, s);
		}
		goto out;
	}
	if (type && !strcmp(type, "unavailable")) {
		json_object_del(who, nick);
		if (!strcmp(nick, str(r, "nick")) && !has_status(user, "303"))
			tell(json_pack("{ss,ss}", "type", "left", "room", bare));
		goto out;
	}
	if (type) goto out;
	// the service tells who it really is, a nick is worth nothing
	item = user?xmpp_stanza_get_child_by_name(user, "item"):NULL;
	if ((jid = item?xmpp_stanza_get_attribute(item, "jid"):NULL)) {
		char *real = bare_jid(jid);
		json_object_set_new(who, nick, json_string(real));
		free(real);
	} else json_object_del(who, nick);
	if (has_status(user, "110")) {
		json_object_set_new(r, "nick", json_string(nick));
		if (has_status(user, "201")) configure(bare, r, on_configured);
		else tell(json_pack("{ss,ss,sb}", "type", "joined", "room", bare, "created", 0));
	}
out:
	free(bare);

	return 1;
}

/* messages */

static size_t on_data(char *data, size_t size, size_t n, void *arg) {
	buf_t *b = arg;

	if (b->len + n > MAX_IMAGE) return 0;
	buf_add(b, data, n);

	return n;
}

/* an owner sent the address of a file, get it if it is an image */
static void add_image(json_t *msg, const char *url) {
	CURL *c;
	CURLcode ret;
	buf_t b = { 0 };
	json_t *image;

	if (!strncmp(url, "aesgcm://", 9)) {
		json_object_set_new(msg, "encrypted", json_true());
		return;
	}
	if (strncmp(url, "https://", 8)) return;
	if (!(c = curl_easy_init())) return;
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
	curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "https");
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_MAXREDIRS, 3L);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, (long)IMAGE_TIME);
	curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
	if (x.config->cafile) curl_easy_setopt(c, CURLOPT_CAINFO, x.config->cafile);
	if ((ret = curl_easy_perform(c)))
		json_object_set_new(msg, "problem", json_string(ret == CURLE_WRITE_ERROR?
					"it is larger than 32 MB":curl_easy_strerror(ret)));
	else if ((image = images_block(b.data, b.len))) json_object_set_new(msg, "image", image);
	else json_object_set_new(msg, "problem", json_string("it is not a PNG, JPEG, GIF or WebP image"));
	curl_easy_cleanup(c);
	buf_free(&b);
	x.heard = time(NULL);
}

static int on_message(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	const char *from = xmpp_stanza_get_from(stanza), *type = xmpp_stanza_get_type(stanza), *nick;
	int group = type && !strcmp(type, "groupchat"), encrypted;
	char *bare = bare_jid(from), *body = xmpp_message_get_body(stanza), *url = NULL;
	json_t *r = json_object_get(x.rooms, bare), *msg;
	const char *who = bare;
	xmpp_stanza_t *s;

	x.heard = time(NULL);
	if (type && !strcmp(type, "error")) {
		// the service forgot us
		if (r && (s = xmpp_stanza_get_child_by_name(stanza, "error")) &&
				xmpp_stanza_get_child_by_name(s, "not-acceptable")) join(bare);
		goto out;
	}
	// old ones are not for now
	if (xmpp_stanza_get_child_by_name_and_ns(stanza, "delay", "urn:xmpp:delay")) goto out;
	if (group) {
		if (!r || !(nick = strchr(from, '/')) || !strcmp(++nick, str(r, "nick"))) goto out;
		who = str(json_object_get(r, "who"), nick);
	} else if (r) goto out;	// in private from a room, or an invitation
	if (!is_owner(who)) goto out;
	encrypted = xmpp_stanza_get_child_by_name_and_ns(stanza, "encrypted", "eu.siacs.conversations.axolotl") ||
		xmpp_stanza_get_child_by_name_and_ns(stanza, "encrypted", "urn:xmpp:omemo:2") ||
		xmpp_stanza_get_child_by_name_and_ns(stanza, "x", "jabber:x:encrypted") ||
		xmpp_stanza_get_child_by_name_and_ns(stanza, "openpgp", "urn:xmpp:openpgp:0");
	if (!body && !encrypted) goto out;
	msg = json_pack("{ss,ss,ss,sb,sb}", "type", "message", "from", who, "body", body?body:"",
			"encrypted", encrypted, "corrected", xmpp_stanza_get_child_by_name_and_ns(stanza,
				"replace", "urn:xmpp:message-correct:0") != NULL);
	if (group) json_object_set_new(msg, "room", json_string(bare));
	if ((s = xmpp_stanza_get_child_by_name_and_ns(stanza, "x", "jabber:x:oob")) &&
			(s = xmpp_stanza_get_child_by_name(s, "url"))) url = xmpp_stanza_get_text(s);
	if (body && (url || !strncmp(body, "aesgcm://", 9))) add_image(msg, url?url:body);
	tell(msg);
out:
	if (url) xmpp_free(x.ctx, url);
	if (body) xmpp_free(x.ctx, body);
	free(bare);

	return 1;
}

/* questions of others about us */
static int on_iq(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	const char *type = xmpp_stanza_get_type(stanza), *id = xmpp_stanza_get_id(stanza),
	      *from = xmpp_stanza_get_from(stanza);
	xmpp_stanza_t *q = xmpp_stanza_get_children(stanza), *iq, *e;
	const char *ns;

	x.heard = time(NULL);
	if (!type || !id || (strcmp(type, "get") && strcmp(type, "set"))) return 1;
	while (q && !xmpp_stanza_get_name(q)) q = xmpp_stanza_get_next(q);
	ns = q?xmpp_stanza_get_ns(q):NULL;
	iq = xmpp_iq_new(x.ctx, "result", id);
	if (from) xmpp_stanza_set_to(iq, from);
	if (ns && !strcmp(type, "get") && !strcmp(ns, NS_INFO)) {
		q = new_child(iq, "query", NS_INFO);
		e = new_child(q, "identity", NULL);
		xmpp_stanza_set_attribute(e, "category", "client");
		xmpp_stanza_set_type(e, "bot");
		xmpp_stanza_set_attribute(e, "name", "noeweb");
		xmpp_stanza_set_attribute(new_child(q, "feature", NULL), "var", NS_INFO);
		xmpp_stanza_set_attribute(new_child(q, "feature", NULL), "var", NS_MUC);
		xmpp_stanza_set_attribute(new_child(q, "feature", NULL), "var", NS_STATES);
		xmpp_stanza_set_attribute(new_child(q, "feature", NULL), "var", NS_PING);
	} else if (!ns || strcmp(ns, NS_PING)) {
		xmpp_stanza_set_type(iq, "error");
		e = new_child(iq, "error", NULL);
		xmpp_stanza_set_type(e, "cancel");
		new_child(e, "service-unavailable", "urn:ietf:params:xml:ns:xmpp-stanzas");
	}
	send_stanza(iq);

	return 1;
}

/* connection */

static void online(const char *muc) {
	if (x.muc) return;
	x.muc = estrdup(muc);
	tell(json_pack("{ss,ss}", "type", "online", "muc", muc));
}

static void no_muc(void) {
	if (x.muc) return;
	tell(json_pack("{ss,ss}", "type", "offline", "text", "the server has no service for group chats, "
				"in Prosody: Component \"conference.example.com\" \"muc\""));
}

/* is this service the one with the rooms? */
static int on_info(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	xmpp_stanza_t *q = xmpp_stanza_get_child_by_name(stanza, "query");

	x.asked--;
	for (q = q?xmpp_stanza_get_children(q):NULL; q; q = xmpp_stanza_get_next(q)) {
		const char *name = xmpp_stanza_get_name(q), *var;
		if (!name || strcmp(name, "feature")) continue;
		var = xmpp_stanza_get_attribute(q, "var");
		if (var && !strcmp(var, NS_MUC)) online(xmpp_stanza_get_from(stanza));
	}
	if (!x.asked) no_muc();

	return 0;
}

static int on_items(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	xmpp_stanza_t *q = xmpp_stanza_get_child_by_name(stanza, "query");

	for (q = q?xmpp_stanza_get_children(q):NULL; q; q = xmpp_stanza_get_next(q)) {
		const char *name = xmpp_stanza_get_name(q), *jid;
		xmpp_stanza_t *iq;
		if (!name || strcmp(name, "item") || !(jid = xmpp_stanza_get_attribute(q, "jid"))) continue;
		iq = new_iq("get", jid, on_info, NULL);
		new_child(iq, "query", NS_INFO);
		x.asked++;
		send_stanza(iq);
	}
	if (!x.asked) no_muc();

	return 0;
}

static int on_pong(xmpp_conn_t *conn, xmpp_stanza_t *stanza, void *arg) {
	x.heard = time(NULL);

	return 0;
}

static void on_connection(xmpp_conn_t *conn, xmpp_conn_event_t event, int error,
		xmpp_stream_error_t *stream_error, void *arg) {
	xmpp_stanza_t *p;

	if (event != XMPP_CONN_CONNECT) {
		char *text = stream_error && stream_error->text?estrdup(stream_error->text):
			error > 0?estrdup(strerror(error)):
			error?estrdup("cannot reach the server, or it closed the connection"):estrdup(x.online?"the connection is closed":
					"cannot log in, is the password right?");
		x.online = 0;
		x.gone = 1;
		x.fd = -1;
		tell(json_pack("{ss,ss}", "type", "offline", "text", text));
		free(text);
		return;
	}
	x.online = 1;
	x.heard = x.pinged = time(NULL);
	xmpp_handler_add(conn, on_presence, NULL, "presence", NULL, NULL);
	xmpp_handler_add(conn, on_message, NULL, "message", NULL, NULL);
	xmpp_handler_add(conn, on_iq, NULL, "iq", NULL, NULL);
	send_stanza(xmpp_presence_new(x.ctx));
	for (char **o = x.config->owners; *o; o++) {
		// so that we are not a stranger; the server knows if this was asked before
		p = xmpp_presence_new(x.ctx);
		xmpp_stanza_set_type(p, "subscribe");
		xmpp_stanza_set_to(p, *o);
		send_stanza(p);
	}
	if (x.config->muc) online(x.config->muc);
	else {
		p = new_iq("get", x.server, on_items, NULL);
		new_child(p, "query", NS_ITEMS);
		send_stanza(p);
	}
}

static int on_socket(xmpp_conn_t *conn, void *sock) {
	x.fd = *(int*)sock;

	return xmpp_sockopt_cb_keepalive(conn, sock);
}

/* Something is wrong with the certificate of the server. libstrophe 0.13 crashes
 * after it refuses one, so we stop here; noeweb starts us again later */
static int on_bad_certificate(const xmpp_tlscert_t *cert, const char *errormsg) {
	char *text;

	// this option is only possible for a server on this computer
	if (x.config->insecure) return 1;
	text = easprintf("the certificate of the server is not trusted: %s (see cafile in the "
			"configuration)", errormsg?errormsg:"unknown reason");
	tell(json_pack("{ss,ss}", "type", "offline", "text", text));
	_exit(1);
}

static void open_connection(void) {
	char *jid = easprintf("%s/noeweb", x.config->jid);

	x.gone = x.asked = 0;
	x.busy = now();
	free(x.muc);
	x.muc = NULL;
	x.conn = xmpp_conn_new(x.ctx);
	xmpp_conn_set_flags(x.conn, XMPP_CONN_FLAG_MANDATORY_TLS|XMPP_CONN_FLAG_DISABLE_SM);
	xmpp_conn_set_jid(x.conn, jid);
	xmpp_conn_set_pass(x.conn, x.config->password);
	xmpp_conn_set_sockopt_callback(x.conn, on_socket);
	if (x.config->cafile) xmpp_conn_set_cafile(x.conn, x.config->cafile);
	xmpp_conn_set_certfail_handler(x.conn, on_bad_certificate);
	if (xmpp_connect_client(x.conn, x.config->host, x.config->port, on_connection, NULL) != XMPP_EOK) {
		x.gone = 1;
		tell(json_pack("{ss,ss}", "type", "offline", "text", "cannot connect"));
	}
	free(jid);
}

/* from noeweb */

static void on_command(const char *line, size_t len) {
	json_t *j = json_loadb(line, len, 0, NULL), *r;
	const char *what = str(j, "do"), *room = str(j, "room");

	// noeweb tells it again when we are online
	if (!x.online) goto out;
	r = json_object_get(x.rooms, room);
	if (!strcmp(what, "join")) {
		json_object_set_new(x.rooms, room, json_pack("{ss,ss,ss,s{}}", "name", str(j, "name"),
					"subject", str(j, "subject"), "nick", x.config->nick, "who"));
		join(room);
	} else if (!strcmp(what, "say")) {
		int chat = json_is_true(json_object_get(j, "chat"));
		char *id = xmpp_uuid_gen(x.ctx);
		xmpp_stanza_t *m = xmpp_message_new(x.ctx, chat?"chat":"groupchat", str(j, "to"), id);
		add_text(new_child(m, "body", NULL), str(j, "body"));
		new_child(m, "active", NS_STATES);
		send_stanza(m);
		xmpp_free(x.ctx, id);
	} else if (!strcmp(what, "state") && (!strcmp(str(j, "state"), "composing") ||
				!strcmp(str(j, "state"), "active"))) {
		xmpp_stanza_t *m = xmpp_message_new(x.ctx, "groupchat", room, NULL);
		new_child(m, str(j, "state"), NS_STATES);
		new_child(m, "no-store", "urn:xmpp:hints");
		send_stanza(m);
	} else if (!strcmp(what, "name") && r) {
		json_object_set(r, "name", json_object_get(j, "name"));
		configure(room, r, NULL);
	} else if (!strcmp(what, "invite") && r) invite(room);
	else if (!strcmp(what, "destroy")) {
		xmpp_stanza_t *iq = new_iq("set", room, NULL, NULL);
		new_child(new_child(iq, "query", NS_OWNER), "destroy", NULL);
		send_stanza(iq);
		json_object_del(x.rooms, room);
	}
out:
	json_decref(j);
}

/* returns 0 if noeweb is gone */
static int read_commands(void) {
	char *nl;

	if (buf_read(&x.in, STDIN_FILENO) <= 0) return 0;
	while (x.in.data && (nl = memchr(x.in.data + x.in.pos, '\n', x.in.len - x.in.pos))) {
		size_t len = nl - (x.in.data + x.in.pos);
		on_command(x.in.data + x.in.pos, len);
		buf_consume(&x.in, len + 1);
	}

	return 1;
}

int xmpp_possible(void) {
	return 1;
}

int xmpp_serve(const char *path) {
	xmpp_log_t *log = xmpp_get_default_logger(getenv("NOEWEB_XMPP_DEBUG")?XMPP_LEVEL_DEBUG:XMPP_LEVEL_ERROR);
	int retry = 2, running = 1;
	time_t closed = 0;

	if (!(x.config = xmpp_config_read(path))) FATAL("there is no %s", path);
	signal(SIGPIPE, SIG_IGN);
	curl_global_init(CURL_GLOBAL_DEFAULT);
	xmpp_initialize();
	x.ctx = xmpp_ctx_new(NULL, log);
	x.server = estrdup(strchr(x.config->jid, '@') + 1);
	x.rooms = json_object();
	open_connection();

	while (running) {
		struct pollfd p[2] = { { .fd = STDIN_FILENO, .events = POLLIN }, { .fd = x.fd, .events = POLLIN } };
		int often = !x.gone && (!x.online || now() - x.busy < BUSY_TIME);
		time_t t;

		// libstrophe does not tell what it still has to do, so after something
		// happened we look often for a while. A quiet connection costs nothing
		if (poll(p, 2, often?20:1000) > 0) {
			x.busy = now();
			if (p[0].revents) running = read_commands();
		}
		t = time(NULL);
		if (x.gone) {
			if (x.conn) {
				xmpp_conn_release(x.conn);
				x.conn = NULL;
				closed = t;
				json_object_clear(x.rooms);
			}
			if (t - closed >= retry) {
				retry = 2*retry > MAX_RETRY?MAX_RETRY:2*retry;
				open_connection();
			}
			continue;
		}
		xmpp_run_once(x.ctx, 0);
		if (!x.online) continue;
		if (x.muc) retry = 2;
		if (t - x.pinged >= PING_TIME) {
			xmpp_stanza_t *iq = new_iq("get", x.server, on_pong, NULL);
			new_child(iq, "ping", NS_PING);
			x.pinged = t;
			x.busy = now();
			send_stanza(iq);
		}
		if (t - x.heard > 2*PING_TIME + 30) {
			// dead, but nobody told us
			x.heard = t;
			xmpp_disconnect(x.conn);
		}
	}
	if (x.online) {
		double end = now() + 3;
		xmpp_disconnect(x.conn);
		while (!x.gone && now() < end) xmpp_run_once(x.ctx, 50);
	}
	if (x.conn) xmpp_conn_release(x.conn);
	xmpp_ctx_free(x.ctx);
	xmpp_shutdown();
	curl_global_cleanup();
	json_decref(x.rooms);
	buf_free(&x.in);
	free(x.muc);
	free(x.server);
	xmpp_config_free(x.config);

	return 0;
}

#endif /* HAVE_STROPHE */
