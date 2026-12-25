/* md.h - shows markdown while it arrives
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
#ifndef NOETTY_MD_H
#define NOETTY_MD_H 1

#include <stddef.h>

/* What is printed can not be changed anymore, so text is kept back if its
 * meaning is not clear yet: the start of a line, a '**' without its partner,
 * a line of code, a table. */
void md_text(const char*, size_t);

/* the text is complete, print what is left */
void md_end(void);

/* show the markdown as it is */
extern int md_raw;

#endif /* NOETTY_MD_H */
