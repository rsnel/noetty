/* chat.h - conversations in XMPP group chats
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
#ifndef NOETTY_CHAT_H
#define NOETTY_CHAT_H 1

#include <poll.h>
#include <jansson.h>
#include "talk.h"

/* One room to manage (start, list, continue), and one for each conversation. The
 * rooms stay when a conversation stops, writing in one continues it. Without a
 * configuration these functions do nothing */

/* config: the file; state: the directory where we remember the rooms */
void chat_init(const char *config, const char *state, const char *logdir);

/* for talk_event */
void chat_event(talk_t*, const json_t *msg);

/* call these around poll(), and after the talks */
size_t chat_count(void);
void chat_before(struct pollfd*);
void chat_after(const struct pollfd*);

void chat_free(void);

#endif /* NOETTY_CHAT_H */
