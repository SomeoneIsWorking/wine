/*
 * Unix library interface for shell32
 *
 * Copyright 2026 SomeoneIsWorking
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "wine/unixlib.h"

struct file_request_open_params
{
    const char *text;
    UINT        size;
    int         fd;       /* out */
};

struct file_request_read_params
{
    int   fd;
    int   timeout;        /* milliseconds, -1 for none */
    char *buffer;
    UINT  size;
    UINT  read;           /* out */
};

struct file_request_fd_params
{
    int fd;
};

enum shell32_funcs
{
    unix_file_request_available,
    unix_file_request_open,
    unix_file_request_read,
    unix_file_request_cancel,
    unix_file_request_close,
    unix_funcs_count,
};
