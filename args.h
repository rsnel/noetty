/* args.h - shows the arguments of a tool while the model writes them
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
#ifndef NOETTY_ARGS_H
#define NOETTY_ARGS_H 1

#include <stddef.h>
#include "ui.h"

/* The arguments are a JSON object that arrives in pieces. It is printed as
 *
 *   key: value
 *   key:
 *     value with
 *     more lines
 */
void args_start(void);

void args_text(const char*, size_t);

/* print what was kept back, returns if the object was complete */
int args_end(void);

/* print text with an indent; it may be a part of a line */
void args_indented(style_t, const char *indent, const char*, size_t);

/* the colour for the value of this argument */
style_t args_style(const char *key);

#endif /* NOETTY_ARGS_H */
