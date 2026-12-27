/* mcp.h - lets the agent search the logs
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
#ifndef NOETTY_MCP_H
#define NOETTY_MCP_H 1

/* the configuration with which noeta starts us (noetty --mcp LOGFILE) as an
 * MCP server, to be freed by the caller */
char *mcp_config(const char *logfile);

/* be that server, on stdin and stdout; returns the exit status */
int mcp_serve(const char *logfile);

#endif /* NOETTY_MCP_H */
