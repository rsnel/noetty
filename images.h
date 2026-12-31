/* images.h - images that go with a prompt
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
#ifndef NOETTY_IMAGES_H
#define NOETTY_IMAGES_H 1

#include <jansson.h>

/* An image has a number, a prompt with "[Image #1]" in it brings that image. An
 * image that cannot be used gives a message on the screen, and returns 0. */

int images_add_file(const char *path);

/* what is on the clipboard of the desktop */
int images_add_clipboard(void);

/* If text is a list of image files and nothing else, as a terminal pastes it
 * if you drop them: what to put in the prompt, to be freed by the caller. Or
 * else NULL */
char *images_dropped(const char *text);

/* adds the images in this prompt to a list of content blocks */
void images_add_blocks(json_t *list, const char *text);

/* the content block for the data of an image, or NULL if it is something else */
json_t *images_block(const char *data, size_t len);

void images_free(void);

#endif /* NOETTY_IMAGES_H */
