/* talk.h - the conversations that are running, each in a process of its own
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
#ifndef NOETTY_TALK_H
#define NOETTY_TALK_H 1

#include <poll.h>
#include <jansson.h>
#include "http.h"

/* A browser gets the messages of noeta as they are, with messages of ourselves
 * between them, {"type":"noeweb","subtype":...}:
 *
 * prompt {uuid, content}: somebody sent this
 * answered {request_id, behavior}: a question that is not there anymore
 * stderr {text}, ended {status}
 *
 * All of it is kept as long as the conversation runs, without what is replaced
 * by something later (the pieces of a reply), so a browser can come and go */
typedef struct talk_s talk_t;

extern const char *talk_exec, *talk_logdir;
extern char **talk_args;	// for the worker, ends with NULL
extern void (*talk_changed)(void);	// something in the list

/* called for every message, also our own, after we handled it */
extern void (*talk_event)(talk_t*, const json_t *msg);

/* resume can be NULL; returns NULL if it did not work, then errno tells why */
talk_t *talk_start(const char *cwd, const char *resume, const char *model, const char *mode);

/* key can also be the ID of the session */
talk_t *talk_find(const char *key);

const char *talk_key(const talk_t*);

/* {key, id, cwd, title, busy, asks, ended, used} of each */
json_t *talk_list(void);

const char *talk_id(const talk_t*);	// of the session, "" if it is not known yet
const char *talk_cwd(const talk_t*);
const char *talk_title(const talk_t*);	// or ""
int talk_is_replaying(const talk_t*);	// what comes is from before
int talk_is_busy(const talk_t*);	// and not waiting for an answer
int talk_is_ended(const talk_t*);	// or it will
int talk_was_resumed(const talk_t*);	// it is an older session

/* the oldest question that waits for an answer, or NULL */
const json_t *talk_question(const talk_t*);

/* These return NULL, or what is wrong */
const char *talk_prompt(talk_t*, json_t *content);
const char *talk_control(talk_t*, json_t *request);
const char *talk_answer(talk_t*, const json_t *answer);

/* interrupt what it is doing, also if that is waiting for an answer */
void talk_interrupt(talk_t*);

/* stop the process, or forget the conversation if it is already gone */
void talk_stop(talk_t*);

/* send everything after event number from, and what comes later */
void talk_watch(talk_t*, http_t*, unsigned long from);

/* for http_on_close */
void talk_unwatch(void *arg);

/* an event for every browser that watches something */
void talk_broadcast(const char *name, const char *data);

/* a browser that watches no conversation, only what is broadcast */
void talk_watch_none(http_t*);

/* call these around poll() */
size_t talk_count(void);
void talk_before(struct pollfd*);
void talk_after(const struct pollfd*);

/* Stop those that nobody looks at and that do nothing, after so many seconds (0:
 * never). Forget those that were stopped, if nobody looks at them */
void talk_expire(int idle);

/* stop everything, waits for it */
void talk_free(void);

#endif /* NOETTY_TALK_H */
