/* sessions.h - lists the sessions in the logs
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
#ifndef NOETTY_SESSIONS_H
#define NOETTY_SESSIONS_H 1

#include <jansson.h>

/* print every session that has a log in logdir, the last one used at the end */
void sessions_list(const char *logdir);

/* the same as an array of {id, cwd, title, used}, the last one used first */
json_t *sessions_json(const char *logdir);

/* If there are sessions in the directory cwd, ask the user which one to
 * continue. Returns its id, or NULL for a new one. For use before ui_init() */
char *sessions_choose(const char *logdir, const char *cwd);

/* the directory in a request, for old logs that do not tell it, or NULL */
char *sessions_cwd(const char *line);

int sessions_same_dir(const char*, const char*);

/* for scandir() */
struct dirent;
int sessions_is_log(const struct dirent*);

#endif /* NOETTY_SESSIONS_H */
