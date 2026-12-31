/* xmpp.h - the connection of noeweb with an XMPP server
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
#ifndef NOETTY_XMPP_H
#define NOETTY_XMPP_H 1

/* ~/.config/noeweb/xmpp.conf, lines with "name = value" */
typedef struct xmpp_config_s {
	char *jid, *password;	// of noeweb
	char **owners;		// bare JIDs that may use it, ends with NULL
	char *muc;		// the group chat service, NULL: ask the server
	char *nick;		// in the rooms
	char *host;		// NULL: what the DNS says
	int port;		// 0: the default
	char *cafile;		// NULL: those of the system
	int insecure;		// do not check the certificate, only on this computer
	int web_rooms;		// a room for new conversations from the web pages too
} xmpp_config_t;

/* the path of the configuration, to be freed by the caller */
char *xmpp_config_path(void);

/* returns NULL if there is none; stops if it is wrong */
xmpp_config_t *xmpp_config_read(const char *path);

void xmpp_config_free(xmpp_config_t*);

/* is this compiled with libstrophe? */
int xmpp_possible(void);

/* Be connected, in a process of our own. Commands are JSON on stdin, one per line:
 *
 * {"do":"join","room":JID,"name":...,"subject":...}	makes it if it is not there
 * {"do":"name","room":JID,"name":...}
 * {"do":"invite","room":JID}				all owners
 * {"do":"say","to":JID,"body":...,"chat":bool}		chat: to a person
 * {"do":"state","room":JID,"state":"composing"|"active"}
 * {"do":"destroy","room":JID}
 *
 * and on stdout:
 *
 * {"type":"online","muc":JID}, {"type":"offline","text":...}
 * {"type":"joined","room":JID,"created":bool}
 * {"type":"failed","room":JID,"text":...}, {"type":"left","room":JID}
 * {"type":"message","room":JID or absent,"from":bare JID,"body":...,
 *	"encrypted":bool,"corrected":bool,"image":{block} or "problem":...}
 *
 * Only messages of owners are told, and not old ones. It stops when stdin ends */
int xmpp_serve(const char *config);

#endif /* NOETTY_XMPP_H */
