/* worker.h - noeta for one conversation of noeweb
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
#ifndef NOETTY_WORKER_H
#define NOETTY_WORKER_H 1

#include "engine.h"

/* Runs noeta in the current directory, with the proxy. Our stdin goes to noeta.
 * What comes from noeta goes to stdout, with lines of ourselves between it:
 *
 * {"type":"noeweb_start","log":...,"origin":...}
 * {"type":"noeweb_net","active":n,"state":...,"silence":s,"in":kB/s,"out":kB/s,
 *	"failed":bool}	(every second, if there is something)
 * {"type":"noeweb_trouble","text":...}
 *
 * It ends when stdin ends. Returns the exit status */
int worker_run(const engine_options_t*, char **args);

#endif /* NOETTY_WORKER_H */
