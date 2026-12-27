/* calls.h - finds the tool calls of the model in the logs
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
#ifndef NOETTY_CALLS_H
#define NOETTY_CALLS_H 1

#include <stddef.h>
#include <jansson.h>

typedef enum call_status_e {
	CALL_UNKNOWN,	// there is no result in the log
	CALL_OK, CALL_FAILED,
	CALL_CUT	// the model did not finish it, input is a string
} call_status_t;

typedef struct call_s {
	char *ref;	// LOG/NUMBER, stays the same when the log grows
	char *id, *name, *time;
	json_t *input;
	char *result;	// or NULL
	call_status_t status;
	int partial;	// a Read that did not give the whole file
	size_t index;		// in the list
	struct call_s *same;	// others with the same id
} call_t;

typedef struct calls_s {
	call_t **list;	// the oldest first
	size_t n, size;
	int logs;
	char *cwd;	// where the session works
	json_t *ids;
} calls_t;

/* All calls in the logs next to logfile, of sessions that worked in the same
 * directory as the session of logfile. */
void calls_load(calls_t*, const char *logfile);

void calls_free(calls_t*);

const char *call_status(const call_t*);

/* an argument that is a string, or "" */
const char *call_arg(const call_t*, const char *key);

#endif /* NOETTY_CALLS_H */
