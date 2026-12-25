/*
 * Unix library for shell32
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "wine/debug.h"
#include "unixlib.h"

WINE_DEFAULT_DEBUG_CHANNEL(shell);

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define SEND_TIMEOUT 3000

static int wait_fd( int fd, short events, int timeout )
{
    struct pollfd pfd = { .fd = fd, .events = events };
    int ret;

    while ((ret = poll( &pfd, 1, timeout )) < 0 && errno == EINTR) /* nothing */;
    return ret;
}

static BOOL send_all( int fd, const char *data, size_t size )
{
    while (size)
    {
        ssize_t ret = send( fd, data, size, MSG_NOSIGNAL );

        if (ret > 0)
        {
            data += ret;
            size -= ret;
        }
        else if (ret < 0 && errno == EINTR) continue;
        else if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                 wait_fd( fd, POLLOUT, SEND_TIMEOUT ) > 0) continue;
        else return FALSE;
    }
    return TRUE;
}

static NTSTATUS file_request_available( void *args )
{
    const char *path = getenv( "WINE_FILE_REQUESTS" );
    struct stat st;

    if (!path || stat( path, &st ) || !S_ISSOCK( st.st_mode )) return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

static NTSTATUS file_request_open( void *args )
{
    struct file_request_open_params *params = args;
    const char *path = getenv( "WINE_FILE_REQUESTS" );
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    char process[32];
    int fd;

    params->fd = -1;
    if (!path || !*path) return STATUS_NOT_SUPPORTED;
    if (strlen( path ) >= sizeof(addr.sun_path)) return STATUS_NAME_TOO_LONG;
    strcpy( addr.sun_path, path );

    if ((fd = socket( AF_UNIX, SOCK_STREAM, 0 )) == -1) return STATUS_UNSUCCESSFUL;
    fcntl( fd, F_SETFD, FD_CLOEXEC );
    fcntl( fd, F_SETFL, O_NONBLOCK );
#ifdef SO_NOSIGPIPE
    setsockopt( fd, SOL_SOCKET, SO_NOSIGPIPE, &(int){ 1 }, sizeof(int) );
#endif

    snprintf( process, sizeof(process), "process=%d\n", (int)getpid() );
    if (connect( fd, (struct sockaddr *)&addr, sizeof(addr) ) ||
        !send_all( fd, process, strlen( process )) ||
        !send_all( fd, params->text, params->size ))
    {
        WARN( "nobody answers at %s: %s\n", debugstr_a(path), strerror( errno ));
        close( fd );
        return STATUS_CONNECTION_REFUSED;
    }
    params->fd = fd;
    return STATUS_SUCCESS;
}

static NTSTATUS file_request_read( void *args )
{
    struct file_request_read_params *params = args;
    ssize_t ret;

    params->read = 0;
    for (;;)
    {
        if ((ret = recv( params->fd, params->buffer, params->size, 0 )) > 0) break;
        if (!ret) return STATUS_PIPE_BROKEN;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return STATUS_PIPE_BROKEN;
        if (!(ret = wait_fd( params->fd, POLLIN, params->timeout ))) return STATUS_TIMEOUT;
        if (ret < 0) return STATUS_PIPE_BROKEN;
    }
    params->read = ret;
    return STATUS_SUCCESS;
}

/* ends a read in another thread */
static NTSTATUS file_request_cancel( void *args )
{
    struct file_request_fd_params *params = args;

    shutdown( params->fd, SHUT_RDWR );
    return STATUS_SUCCESS;
}

static NTSTATUS file_request_close( void *args )
{
    struct file_request_fd_params *params = args;

    close( params->fd );
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    file_request_available,
    file_request_open,
    file_request_read,
    file_request_cancel,
    file_request_close,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

typedef ULONG PTR32;

static NTSTATUS wow64_file_request_open( void *args )
{
    struct
    {
        PTR32 text;
        UINT  size;
        int   fd;
    } *params32 = args;
    struct file_request_open_params params = { ULongToPtr( params32->text ), params32->size };
    NTSTATUS status = file_request_open( &params );

    params32->fd = params.fd;
    return status;
}

static NTSTATUS wow64_file_request_read( void *args )
{
    struct
    {
        int   fd;
        int   timeout;
        PTR32 buffer;
        UINT  size;
        UINT  read;
    } *params32 = args;
    struct file_request_read_params params =
    {
        params32->fd, params32->timeout, ULongToPtr( params32->buffer ), params32->size
    };
    NTSTATUS status = file_request_read( &params );

    params32->read = params.read;
    return status;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    file_request_available,
    wow64_file_request_open,
    wow64_file_request_read,
    file_request_cancel,
    file_request_close,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif  /* _WIN64 */
