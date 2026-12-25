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

/*
 * The request goes to the Unix socket named in WINE_FILE_REQUESTS as lines of name=value in
 * UTF-8, paths as Unix paths, with %, CR and LF written as %25, %0D and %0A:
 *
 *   process=<Unix process id>
 *   request=open|save|folder
 *   title= folder= name= extension=
 *   several=1 must-exist=1 ask-replace=1 ask-create=1
 *   filter=<name>, then its pattern=<*.png> lines and extension=
 *   selected=<index of the filter it starts on>
 *   end
 *
 * The answer is "asking" at once, then "cancelled", or a path= for each one chosen, filter=<index>
 * and "chosen". "refused", or a connection that closes, leaves the request unanswered.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "shlwapi.h"
#include "winternl.h"
#include "unixlib.h"
#include "wine/debug.h"
#include "wine/filerequest.h"

WINE_DEFAULT_DEBUG_CHANNEL(shell);

/* how long the other side has to say that it asks */
#define ASKING_TIMEOUT 3000

struct text
{
    char  *data;
    SIZE_T len;
    SIZE_T size;
    BOOL   failed;
};

static void append( struct text *text, const char *data, SIZE_T len )
{
    if (text->failed) return;
    if (text->size - text->len < len)
    {
        SIZE_T size = max( text->size * 2, text->len + len + 256 );
        char *grown = realloc( text->data, size );

        if (!grown)
        {
            text->failed = TRUE;
            return;
        }
        text->data = grown;
        text->size = size;
    }
    memcpy( text->data + text->len, data, len );
    text->len += len;
}

static void append_line( struct text *text, const char *name, const char *value )
{
    append( text, name, strlen( name ));
    append( text, "=", 1 );
    for ( ; *value; value++)
    {
        if (*value == '%') append( text, "%25", 3 );
        else if (*value == '\r') append( text, "%0D", 3 );
        else if (*value == '\n') append( text, "%0A", 3 );
        else append( text, value, 1 );
    }
    append( text, "\n", 1 );
}

static void append_text( struct text *text, const char *name, const WCHAR *value, int len )
{
    char *utf8;
    int size;

    if (!value || !len || !*value) return;
    size = WideCharToMultiByte( CP_UTF8, 0, value, len, NULL, 0, NULL, NULL );
    if (!(utf8 = malloc( size + 1 )))
    {
        text->failed = TRUE;
        return;
    }
    WideCharToMultiByte( CP_UTF8, 0, value, len, utf8, size, NULL, NULL );
    utf8[size] = 0;
    append_line( text, name, utf8 );
    free( utf8 );
}

static void append_flag( struct text *text, const char *name, BOOL set )
{
    if (set) append_line( text, name, "1" );
}

/* the folder, or the nearest one above it that exists */
static void append_folder( struct text *text, const WCHAR *folder )
{
    WCHAR *path;
    char *unix_path = NULL;

    if (!folder || !*folder || !(path = wcsdup( folder ))) return;
    while (GetFileAttributesW( path ) == INVALID_FILE_ATTRIBUTES)
        if (!PathRemoveFileSpecW( path )) break;
    if (*path && (unix_path = wine_get_unix_file_name( path )))
        append_line( text, "folder", unix_path );
    HeapFree( GetProcessHeap(), 0, unix_path );
    free( path );
}

static void append_filter( struct text *text, const struct file_request_filter *filter, BOOL extension )
{
    const WCHAR *spec = filter->spec, *end, *ext;
    int len;

    append_text( text, "filter", filter->name && *filter->name ? filter->name : spec, -1 );
    for ( ; *spec; spec = *end ? end + 1 : end)
    {
        if (!(end = wcschr( spec, ';' ))) end = spec + wcslen( spec );
        while (*spec == ' ') spec++;
        for (len = end - spec; len > 0 && spec[len - 1] == ' '; len--) /* nothing */;
        if (len <= 0) continue;
        /* takes names without a dot as well */
        if (len == 3 && !wcsncmp( spec, L"*.*", 3 )) len = 1;
        append_text( text, "pattern", spec, len );

        /* the first pattern's, unless it stands for several */
        if (!extension) continue;
        extension = FALSE;
        for (ext = spec; ext < spec + len && *ext != '.'; ext++) /* nothing */;
        if (++ext >= spec + len) continue;
        len -= ext - spec;
        if (wcscspn( ext, L"*?" ) >= len) append_text( text, "extension", ext, len );
    }
}

static void append_request( struct text *text, const struct file_request *request )
{
    static const char *kinds[] = { "open", "save", "folder" };
    UINT i;

    append_line( text, "request", kinds[request->kind] );
    append_text( text, "title", request->title, -1 );
    append_folder( text, request->folder );
    append_text( text, "name", request->name, -1 );
    append_text( text, "extension", request->extension, -1 );
    append_flag( text, "several", request->flags & FILE_REQUEST_SEVERAL );
    append_flag( text, "must-exist", request->flags & FILE_REQUEST_MUST_EXIST );
    append_flag( text, "ask-replace", request->flags & FILE_REQUEST_ASK_REPLACE );
    append_flag( text, "ask-create", request->flags & FILE_REQUEST_ASK_CREATE );
    for (i = 0; i < request->filter_count; i++)
        append_filter( text, &request->filters[i], request->flags & FILE_REQUEST_FILTER_EXT );
    if (request->filter_count)
    {
        char index[16];
        sprintf( index, "%u", request->filter );
        append_line( text, "selected", index );
    }
    append( text, "end\n", 4 );
}

struct answer
{
    int    fd;
    WCHAR *paths;
    SIZE_T len;       /* in characters, without the last terminator */
    UINT   path_count;
    UINT   filter;
    BOOL   asking;
    enum file_request_result result;
};

static int hex_digit( char c )
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static void unescape( char *str )
{
    char *out = str;
    int high, low;

    for ( ; *str; str++)
    {
        if (*str == '%' && (high = hex_digit( str[1] )) >= 0 && (low = hex_digit( str[2] )) >= 0)
        {
            *out++ = high << 4 | low;
            str += 2;
        }
        else *out++ = *str;
    }
    *out = 0;
}

static BOOL add_path( struct answer *answer, const char *unix_path )
{
    WCHAR *path, *grown;
    SIZE_T len;

    if (*unix_path != '/' || !(path = wine_get_dos_file_name( unix_path )))
    {
        WARN( "no DOS path for %s\n", debugstr_a(unix_path) );
        return FALSE;
    }
    len = wcslen( path ) + 1;
    if (answer->paths)
        grown = HeapReAlloc( GetProcessHeap(), 0, answer->paths, (answer->len + len + 1) * sizeof(WCHAR) );
    else
        grown = HeapAlloc( GetProcessHeap(), 0, (len + 1) * sizeof(WCHAR) );
    if (grown)
    {
        answer->paths = grown;
        memcpy( answer->paths + answer->len, path, len * sizeof(WCHAR) );
        answer->len += len;
        answer->paths[answer->len] = 0;
        answer->path_count++;
    }
    HeapFree( GetProcessHeap(), 0, path );
    return grown != NULL;
}

/* returns FALSE after the last line */
static BOOL handle_line( struct answer *answer, char *line )
{
    char *value;

    TRACE( "%s\n", debugstr_a(line) );
    if (!strcmp( line, "asking" )) answer->asking = TRUE;
    else if (!strcmp( line, "cancelled" ))
    {
        answer->result = FILE_REQUEST_CANCELLED;
        return FALSE;
    }
    else if (!strcmp( line, "chosen" ))
    {
        if (answer->path_count) answer->result = FILE_REQUEST_CHOSEN;
        return FALSE;
    }
    else if (!strcmp( line, "refused" )) return FALSE;
    else if ((value = strchr( line, '=' )))
    {
        *value++ = 0;
        unescape( value );
        if (!strcmp( line, "path" )) return add_path( answer, value );
        if (!strcmp( line, "filter" )) answer->filter = strtoul( value, NULL, 10 );
    }
    return TRUE;
}

static DWORD CALLBACK read_answer( void *arg )
{
    struct answer *answer = arg;
    struct text text = { 0 };
    char buffer[1024], *line, *end;

    for (;;)
    {
        struct file_request_read_params params =
        {
            answer->fd, answer->asking ? -1 : ASKING_TIMEOUT, buffer, sizeof(buffer)
        };

        if (WINE_UNIX_CALL( unix_file_request_read, &params )) break;
        append( &text, buffer, params.read );
        if (text.failed) break;
        for (line = text.data; (end = memchr( line, '\n', text.data + text.len - line )); line = end + 1)
        {
            *end = 0;
            if (!handle_line( answer, line )) goto done;
        }
        text.len -= line - text.data;
        memmove( text.data, line, text.len );
    }
done:
    free( text.data );
    return 0;
}

/* handles messages until the thread ends; returns FALSE when the program quits meanwhile */
static BOOL wait_thread( HANDLE thread, int fd )
{
    MSG msg;

    while (MsgWaitForMultipleObjectsEx( 1, &thread, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE ) == WAIT_OBJECT_0 + 1)
    {
        if (!PeekMessageW( &msg, 0, 0, 0, PM_REMOVE )) continue;
        if (msg.message == WM_QUIT)
        {
            struct file_request_fd_params params = { fd };

            WINE_UNIX_CALL( unix_file_request_cancel, &params );
            WaitForSingleObject( thread, INFINITE );
            PostQuitMessage( msg.wParam );
            return FALSE;
        }
        TranslateMessage( &msg );
        DispatchMessageW( &msg );
    }
    return TRUE;
}

/***********************************************************************
 *           __wine_can_ask_for_files   (SHELL32.@)
 */
BOOL CDECL __wine_can_ask_for_files(void)
{
    return !WINE_UNIX_CALL( unix_file_request_available, NULL );
}

/***********************************************************************
 *           __wine_ask_for_files   (SHELL32.@)
 */
enum file_request_result CDECL __wine_ask_for_files( HWND owner, const struct file_request *request,
                                                     struct file_request_choice *choice )
{
    struct answer answer = { .fd = -1, .filter = request->filter, .result = FILE_REQUEST_UNANSWERED };
    struct file_request_open_params params;
    struct file_request_fd_params close_params;
    struct text text = { 0 };
    HWND focus;
    HANDLE thread;
    NTSTATUS status;

    memset( choice, 0, sizeof(*choice) );

    append_request( &text, request );
    params.text = text.data;
    params.size = text.len;
    status = text.failed ? STATUS_NO_MEMORY : WINE_UNIX_CALL( unix_file_request_open, &params );
    free( text.data );
    if (status) return FILE_REQUEST_UNANSWERED;

    answer.fd = params.fd;
    if ((thread = CreateThread( NULL, 0, read_answer, &answer, 0, NULL )))
    {
        focus = GetFocus();
        if (owner) owner = GetAncestor( owner, GA_ROOT );
        if (owner && !IsWindowEnabled( owner )) owner = 0;
        if (owner) EnableWindow( owner, FALSE );

        if (!wait_thread( thread, answer.fd )) answer.result = FILE_REQUEST_CANCELLED;
        CloseHandle( thread );

        if (owner) EnableWindow( owner, TRUE );
        if (focus && !GetFocus() && IsWindow( focus )) SetFocus( focus );
    }
    close_params.fd = answer.fd;
    WINE_UNIX_CALL( unix_file_request_close, &close_params );

    TRACE( "result %u, %u paths\n", answer.result, answer.path_count );
    if (answer.result == FILE_REQUEST_CHOSEN)
    {
        choice->paths = answer.paths;
        choice->path_count = answer.path_count;
        choice->filter = answer.filter < request->filter_count ? answer.filter : request->filter;
    }
    else HeapFree( GetProcessHeap(), 0, answer.paths );
    return answer.result;
}
