/*
 * Shows client windows' buffers through the system's compositor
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

/* Runs in the Java process. Each client window's process connects here and hands over its buffers,
 * which go to a surface control of the window's view as they are: no copy, one frame at a time. */

#if 0
#pragma makedep unix
#endif

#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__

#include "config.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "android.h"
#include "presenter.h"
#include "wine/list.h"

#define PRESENTER_ERR(...) p__android_log_print( ANDROID_LOG_ERROR, "wineandroid.drv", __VA_ARGS__ )

struct frame
{
    int slot;
    int fence;
};

/* a client window's view on the screen */
struct view
{
    struct list      entry;
    int              hwnd;
    ANativeWindow   *window;
    int              width;
    int              height;
};

struct presenter
{
    struct list      entry;
    int              refs;
    int              socket;
    int              hwnd;
    AHardwareBuffer *buffers[PRESENTER_SLOTS];
    struct frame     waiting[PRESENTER_SLOTS];
    int              waiting_count;
    ASurfaceControl *control;
    unsigned int     generation;  /* of the control, to know a late completion */
    int              width;
    int              height;
    int              shown;       /* the slot given to the compositor last, -1 for none */
    int              replaced;    /* the slot it replaces, until the compositor confirms */
    BOOL             applying;    /* a transaction has not completed */
    BOOL             drawn;       /* a frame was shown */
};

struct completion
{
    struct presenter *presenter;
    unsigned int      generation;
};

static pthread_mutex_t presenter_lock = PTHREAD_MUTEX_INITIALIZER;
static struct list views = LIST_INIT( views );
static struct list presenters = LIST_INIT( presenters );

static void release_presenter( struct presenter *presenter )
{
    unsigned int i;

    if (--presenter->refs) return;
    for (i = 0; i < PRESENTER_SLOTS; i++) if (presenter->buffers[i]) pAHardwareBuffer_release( presenter->buffers[i] );
    free( presenter );
}

static void release_slot( struct presenter *presenter, int slot, int fence )
{
    struct presenter_release release = { .slot = slot };

    /* a closed connection has nobody left to tell */
    presenter_send( presenter->socket, &release, sizeof(release), fence );
}

static void apply_next_frame( struct presenter *presenter );

/* runs on a binder thread */
static void transaction_completed( void *context, ASurfaceTransactionStats *stats )
{
    struct completion *completion = context;
    struct presenter *presenter = completion->presenter;

    pthread_mutex_lock( &presenter_lock );
    if (completion->generation == presenter->generation)
    {
        if (presenter->replaced != -1)
        {
            int fence = pASurfaceTransactionStats_getPreviousReleaseFenceFd( stats, presenter->control );
            release_slot( presenter, presenter->replaced, fence );
            presenter->replaced = -1;
        }
        presenter->applying = FALSE;
        apply_next_frame( presenter );
    }
    release_presenter( presenter );
    pthread_mutex_unlock( &presenter_lock );
    free( completion );
}

static struct frame take_waiting_frame( struct presenter *presenter )
{
    struct frame frame = presenter->waiting[0];

    presenter->waiting_count--;
    memmove( presenter->waiting, presenter->waiting + 1, presenter->waiting_count * sizeof(frame) );
    return frame;
}

static void drop_waiting_frames( struct presenter *presenter, int keep )
{
    while (presenter->waiting_count > keep)
    {
        struct frame frame = take_waiting_frame( presenter );
        release_slot( presenter, frame.slot, frame.fence );
    }
}

static void set_geometry( struct presenter *presenter, ASurfaceTransaction *transaction, int slot )
{
    AHardwareBuffer_Desc desc;
    ARect source = {0}, destination = { 0, 0, presenter->width, presenter->height };

    pAHardwareBuffer_describe( presenter->buffers[slot], &desc );
    source.right = desc.width;
    source.bottom = desc.height;
    pASurfaceTransaction_setGeometry( transaction, presenter->control, &source, &destination, 0 );
}

/* One frame is applied at a time, since the compositor shows only the last of two applied in one refresh. */
static void apply_next_frame( struct presenter *presenter )
{
    ASurfaceTransaction *transaction;
    struct completion *completion;
    struct frame frame;

    /* the newest frame waits for the window to be shown */
    if (!presenter->control)
    {
        drop_waiting_frames( presenter, 1 );
        return;
    }
    if (presenter->applying || !presenter->waiting_count) return;
    if (!(completion = malloc( sizeof(*completion) ))) return;

    frame = take_waiting_frame( presenter );
    completion->presenter = presenter;
    completion->generation = presenter->generation;
    presenter->refs++;

    transaction = pASurfaceTransaction_create();
    pASurfaceTransaction_setBuffer( transaction, presenter->control, presenter->buffers[frame.slot], frame.fence );
    pASurfaceTransaction_setBufferTransparency( transaction, presenter->control, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE );
    set_geometry( presenter, transaction, frame.slot );
    pASurfaceTransaction_setOnComplete( transaction, completion, transaction_completed );
    pASurfaceTransaction_apply( transaction );
    pASurfaceTransaction_delete( transaction );

    presenter->replaced = presenter->shown;
    presenter->shown = frame.slot;
    presenter->applying = TRUE;
    if (!presenter->drawn) client_window_drawn( presenter->hwnd );
    presenter->drawn = TRUE;
}

/* the frame on the screen waits to be shown again when no newer one does */
static void destroy_control( struct presenter *presenter )
{
    if (!presenter->control) return;
    pASurfaceControl_release( presenter->control );
    presenter->control = NULL;
    presenter->generation++;
    presenter->applying = FALSE;
    if (presenter->replaced != -1) release_slot( presenter, presenter->replaced, -1 );
    if (presenter->shown != -1)
    {
        if (presenter->waiting_count) release_slot( presenter, presenter->shown, -1 );
        else presenter->waiting[presenter->waiting_count++] = (struct frame){ presenter->shown, -1 };
    }
    presenter->replaced = presenter->shown = -1;
}

static void create_control( struct presenter *presenter, const struct view *view )
{
    if (!(presenter->control = pASurfaceControl_createFromWindow( view->window, "wine client window" )))
        PRESENTER_ERR( "no surface control for window %08x", presenter->hwnd );
    presenter->width = view->width;
    presenter->height = view->height;
}

static struct view *find_view( int hwnd )
{
    struct view *view;

    LIST_FOR_EACH_ENTRY( view, &views, struct view, entry ) if (view->hwnd == hwnd) return view;
    return NULL;
}

/* The window's view got a surface, changed its size, or lost its surface (no window). Takes the window. */
void presenter_set_view( int hwnd, ANativeWindow *window, int width, int height )
{
    struct presenter *presenter;
    struct view *view;
    BOOL resized = FALSE;

    pthread_mutex_lock( &presenter_lock );
    if ((view = find_view( hwnd )))
    {
        resized = view->window == window;
        pANativeWindow_release( view->window );
        if (!window)
        {
            list_remove( &view->entry );
            free( view );
            view = NULL;
        }
    }
    else if (window && (view = calloc( 1, sizeof(*view) )))
    {
        view->hwnd = hwnd;
        list_add_tail( &views, &view->entry );
    }
    if (view)
    {
        view->window = window;
        view->width = width;
        view->height = height;
    }

    LIST_FOR_EACH_ENTRY( presenter, &presenters, struct presenter, entry )
    {
        if (presenter->hwnd != hwnd) continue;
        if (view && resized && presenter->control)
        {
            presenter->width = width;
            presenter->height = height;
            if (presenter->shown != -1)
            {
                ASurfaceTransaction *transaction = pASurfaceTransaction_create();
                set_geometry( presenter, transaction, presenter->shown );
                pASurfaceTransaction_apply( transaction );
                pASurfaceTransaction_delete( transaction );
            }
            continue;
        }
        destroy_control( presenter );
        if (view) create_control( presenter, view );
        apply_next_frame( presenter );
    }
    pthread_mutex_unlock( &presenter_lock );
}

static void set_buffer( struct presenter *presenter, int slot, int fd )
{
    AHardwareBuffer *buffer = NULL;

    if (fd != -1)
    {
        int ret = pAHardwareBuffer_recvHandleFromUnixSocket( fd, &buffer );
        if (ret) PRESENTER_ERR( "window %08x slot %d: buffer not received, error %d", presenter->hwnd, slot, ret );
        close( fd );
    }
    if (presenter->buffers[slot]) pAHardwareBuffer_release( presenter->buffers[slot] );
    presenter->buffers[slot] = buffer;
}

static void handle_request( struct presenter *presenter, const struct presenter_request *request, int fd )
{
    if (request->type == PRESENTER_OPEN)
    {
        struct view *view;

        presenter->hwnd = request->id;
        list_add_tail( &presenters, &presenter->entry );
        if ((view = find_view( presenter->hwnd ))) create_control( presenter, view );
        return;
    }
    if (request->id < 0 || request->id >= PRESENTER_SLOTS)
    {
        PRESENTER_ERR( "window %08x: no slot %d", presenter->hwnd, request->id );
        if (fd != -1) close( fd );
        return;
    }
    switch (request->type)
    {
    case PRESENTER_BUFFER:
    case PRESENTER_FREE:
        set_buffer( presenter, request->id, fd );
        break;
    case PRESENTER_PRESENT:
        if (!presenter->buffers[request->id] || presenter->waiting_count == PRESENTER_SLOTS)
        {
            release_slot( presenter, request->id, fd );
            break;
        }
        if (!request->interval) drop_waiting_frames( presenter, 0 );
        presenter->waiting[presenter->waiting_count++] = (struct frame){ request->id, fd };
        apply_next_frame( presenter );
        break;
    default:
        if (fd != -1) close( fd );
        break;
    }
}

static void *serve_client_window( void *arg )
{
    struct presenter *presenter = arg;
    struct presenter_request request;
    int fd;

    while (presenter_recv( presenter->socket, &request, sizeof(request), &fd, 0 ) == sizeof(request))
    {
        pthread_mutex_lock( &presenter_lock );
        handle_request( presenter, &request, fd );
        pthread_mutex_unlock( &presenter_lock );
    }

    pthread_mutex_lock( &presenter_lock );
    if (presenter->hwnd) list_remove( &presenter->entry );
    destroy_control( presenter );
    drop_waiting_frames( presenter, 0 );
    close( presenter->socket );
    release_presenter( presenter );
    pthread_mutex_unlock( &presenter_lock );
    return NULL;
}

static void *accept_client_windows( void *arg )
{
    int listener = (intptr_t)arg, socket;

    for (;;)
    {
        struct presenter *presenter;
        pthread_t thread;

        if ((socket = accept4( listener, NULL, NULL, SOCK_CLOEXEC )) < 0)
        {
            if (errno == EINTR) continue;
            PRESENTER_ERR( "accept4 failed: %s", strerror( errno ) );
            return NULL;
        }
        if (!(presenter = calloc( 1, sizeof(*presenter) )))
        {
            close( socket );
            continue;
        }
        presenter->refs = 1;
        presenter->socket = socket;
        presenter->shown = presenter->replaced = -1;
        if (pthread_create( &thread, NULL, serve_client_window, presenter ))
        {
            PRESENTER_ERR( "no thread for a client window" );
            close( socket );
            free( presenter );
            continue;
        }
        pthread_detach( thread );
    }
}

void presenter_init(void)
{
    int listener = socket( AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0 );
    pthread_t thread;

    if (listener < 0 || bind( listener, (const struct sockaddr *)&presenter_addr, PRESENTER_ADDR_LEN ) < 0 ||
        listen( listener, 32 ) < 0 ||
        pthread_create( &thread, NULL, accept_client_windows, (void *)(intptr_t)listener ))
    {
        PRESENTER_ERR( "failed to serve client windows: %s", strerror( errno ) );
        abort();
    }
    pthread_detach( thread );
}

int presenter_send( int socket, const void *data, size_t size, int fd )
{
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec iov = { (void *)data, size };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1 };
    struct cmsghdr *cmsg;
    ssize_t ret;

    if (fd != -1)
    {
        msg.msg_control = control;
        msg.msg_controllen = sizeof(control);
        cmsg = CMSG_FIRSTHDR( &msg );
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy( CMSG_DATA(cmsg), &fd, sizeof(int) );
    }
    do ret = sendmsg( socket, &msg, MSG_NOSIGNAL ); while (ret < 0 && errno == EINTR);
    if (fd != -1) close( fd );
    return ret == size ? 0 : -1;
}

ssize_t presenter_recv( int socket, void *data, size_t size, int *fd, int flags )
{
    char control[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { data, size };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control) };
    struct cmsghdr *cmsg;
    ssize_t ret;

    *fd = -1;
    do ret = recvmsg( socket, &msg, flags | MSG_CMSG_CLOEXEC ); while (ret < 0 && errno == EINTR);
    if (ret <= 0) return ret;
    for (cmsg = CMSG_FIRSTHDR( &msg ); cmsg; cmsg = CMSG_NXTHDR( &msg, cmsg ))
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) memcpy( fd, CMSG_DATA(cmsg), sizeof(int) );
    return ret;
}
