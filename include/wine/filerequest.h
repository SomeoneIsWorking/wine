/*
 * Files and folders asked of the program that started Wine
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

#ifndef __WINE_WINE_FILEREQUEST_H
#define __WINE_WINE_FILEREQUEST_H

#include <windef.h>

enum file_request_kind
{
    FILE_REQUEST_OPEN,
    FILE_REQUEST_SAVE,
    FILE_REQUEST_FOLDER,
};

#define FILE_REQUEST_SEVERAL         0x0001  /* several may be chosen */
#define FILE_REQUEST_MUST_EXIST      0x0002  /* only what exists may be chosen */
#define FILE_REQUEST_ASK_REPLACE     0x0004  /* ask before a file that exists is chosen to save */
#define FILE_REQUEST_ASK_CREATE      0x0008  /* ask before a file that does not exist is chosen to open */
#define FILE_REQUEST_FILTER_EXT      0x0010  /* a filter's own extension goes before the default one */

struct file_request_filter
{
    const WCHAR *name;
    const WCHAR *spec;      /* "*.png;*.jpg" */
};

struct file_request
{
    enum file_request_kind kind;
    UINT                   flags;
    const WCHAR           *title;
    const WCHAR           *folder;    /* full path to start in */
    const WCHAR           *name;      /* proposed to save under */
    const WCHAR           *extension; /* for a name without one, no dot */
    const struct file_request_filter *filters;
    UINT                   filter_count;
    UINT                   filter;    /* index of the current one */
};

struct file_request_choice
{
    WCHAR *paths;       /* full paths, each terminated, and an empty one; freed with HeapFree */
    UINT   path_count;
    UINT   filter;      /* index of the one it was left on */
};

enum file_request_result
{
    FILE_REQUEST_UNANSWERED,  /* nobody to ask: show a dialog */
    FILE_REQUEST_CHOSEN,
    FILE_REQUEST_CANCELLED,
};

/* Whether WINE_FILE_REQUESTS names a socket to ask at. */
BOOL CDECL __wine_can_ask_for_files(void);

/* Asks at that socket. Handles messages while it waits, with the
 * window that owns the request disabled, as a modal dialog does. */
enum file_request_result CDECL __wine_ask_for_files( HWND owner, const struct file_request *request,
                                                     struct file_request_choice *choice );

#endif  /* __WINE_WINE_FILEREQUEST_H */
