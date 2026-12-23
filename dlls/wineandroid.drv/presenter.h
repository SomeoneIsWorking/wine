/*
 * Messages between a client window's buffer queue and its presenter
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

#ifndef __WINE_ANDROID_PRESENTER_H
#define __WINE_ANDROID_PRESENTER_H

#include <stddef.h>
#include <sys/un.h>

#define PRESENTER_SLOTS 64

/* Each client window has its own connection. A message carries at most one descriptor beside it. */
enum presenter_request_type
{
    PRESENTER_OPEN,     /* id is the window */
    PRESENTER_BUFFER,   /* the slot's buffer comes over the socket in the descriptor */
    PRESENTER_FREE,     /* the slot's buffer is not used again */
    PRESENTER_PRESENT,  /* show the slot's buffer once the descriptor's fence signals */
};

struct presenter_request
{
    enum presenter_request_type type;
    int                         id;        /* window or slot */
    int                         interval;  /* PRESENT: 0 replaces a frame that is still waiting */
};

/* the presenter gave a slot back; the descriptor is a fence that signals when it is off the screen */
struct presenter_release
{
    int slot;
};

static const struct sockaddr_un presenter_addr =
{
    .sun_family = AF_UNIX,
    .sun_path = "\0\\Device\\WineAndroidPresenter",
};
#define PRESENTER_ADDR_LEN ((socklen_t)(offsetof(struct sockaddr_un, sun_path) + sizeof("\0\\Device\\WineAndroidPresenter") - 1))

/* sends one message with an optional descriptor, which it closes; -1 with errno on failure */
extern int presenter_send( int socket, const void *data, size_t size, int fd );
/* returns the size received, 0 at the end of the connection, -1 with errno */
extern ssize_t presenter_recv( int socket, void *data, size_t size, int *fd, int flags );

#endif /* __WINE_ANDROID_PRESENTER_H */
