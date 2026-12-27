/* sse.h - puts the pieces of a streamed reply together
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
#ifndef NOETTY_SSE_H
#define NOETTY_SSE_H 1

#include <stddef.h>
#include <jansson.h>

/* A reply arrives as a stream of events, with a few letters each. This gives
 * the reply that they make together, as if it was not streamed, or as much of
 * it as there is. Returns NULL if there is anything in the stream that we do
 * not know, so nothing gets lost unnoticed. */
json_t *sse_assemble(const char*, size_t);

/* copy a log to stdout, with the replies in it assembled */
void sse_convert_log(const char *filename);

#endif /* NOETTY_SSE_H */
