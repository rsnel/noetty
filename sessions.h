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

/* print every session that has a log in logdir, the last one used at the end */
void sessions_list(const char *logdir);

/* If there are sessions in the directory cwd, ask the user which one to
 * continue. Returns its id, or NULL for a new one. For use before ui_init() */
char *sessions_choose(const char *logdir, const char *cwd);

#endif /* NOETTY_SESSIONS_H */
