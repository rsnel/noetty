/* engine.h - starts noeta, with our plugin and between it and the model our proxy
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
#ifndef NOETTY_ENGINE_H
#define NOETTY_ENGINE_H 1

#include <sys/types.h>

typedef struct engine_options_s {
	const char *noeta;	// the program
	const char *state;	// from engine_state_dir()
	const char *logdir;	// NULL: state
	const char *resume;	// the ID of a session, or NULL
	int search;		// let the agent search the logs
} engine_options_t;

/* mkdir -p, mode 0700 */
void engine_make_dirs(const char *path);

/* where we keep everything, it exists; to be freed by the caller */
char *engine_state_dir(void);

/* Finds out where the model is and starts the proxy. more is a list of options
 * of the user, for noeta. Returns the command line, valid until engine_free() */
char **engine_prepare(const engine_options_t*, char **more);

/* err may be NULL, then the errors go to our stderr */
pid_t engine_start(char **argv, int *in, int *out, int *err);

void engine_free(void);

#endif /* NOETTY_ENGINE_H */
