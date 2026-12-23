/*
 * The native window that Vulkan and OpenGL draw a client window through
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

/* Runs in the window's own process. The buffer queue lives here for the window's whole life, so a swap
 * chain never sees it change; the presenter in the Java process shows the buffers when the window has
 * a view, and gives them back. */

#if 0
#pragma makedep unix
#endif

#define __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__

#include "config.h"

#include <errno.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "android.h"
#include "presenter.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(android);

/* for a client that sets no count, as OpenGL does */
#define DEFAULT_BUFFER_COUNT 3

enum slot_state
{
    SLOT_EMPTY,
    SLOT_FREE,
    SLOT_DEQUEUED,
    SLOT_PRESENTED,
};

struct slot
{
    enum slot_state  state;
    AHardwareBuffer *buffer;
    int              fence;       /* FREE: signals when the buffer can be drawn to */
    unsigned int     generation;  /* the queue's when the buffer was made */
};

struct client_window
{
    struct ANativeWindow win;
    LONG                 ref;
    HWND                 hwnd;
    int                  socket;
    pthread_mutex_t      lock;
    struct slot          slots[PRESENTER_SLOTS];
    unsigned int         generation;    /* changes with the buffers' count or description */
    int                  count;
    int                  width;         /* 0 for the window's own size */
    int                  height;
    int                  format;
    uint64_t             usage;
    int                  interval;
    uint64_t             frame;
    BOOL                 bgra;          /* the swap chain's images are BGRA */
    BOOL                 sizing_queue;  /* a swap chain is being made and has not set its buffer count */
};

static struct client_window *impl_from_window( const struct ANativeWindow *window )
{
    return CONTAINING_RECORD( window, struct client_window, win );
}

static void get_window_size( struct client_window *win, int *width, int *height )
{
    RECT rect = {0};

    NtUserGetClientRect( win->hwnd, &rect, NtUserGetWinMonitorDpi( win->hwnd, MDT_RAW_DPI ));
    *width = max( 1, rect.right );
    *height = max( 1, rect.bottom );
}

static int send_request( struct client_window *win, enum presenter_request_type type, int id, int fd )
{
    struct presenter_request request = { .type = type, .id = id, .interval = win->interval };

    if (!presenter_send( win->socket, &request, sizeof(request), fd )) return 0;
    WARN( "%p: the presenter is gone\n", win->hwnd );
    return -ENODEV;
}

static void empty_slot( struct client_window *win, struct slot *slot )
{
    if (slot->fence != -1) close( slot->fence );
    if (slot->buffer) pAHardwareBuffer_release( slot->buffer );
    slot->fence = -1;
    slot->buffer = NULL;
    slot->state = SLOT_EMPTY;
}

/* takes back the buffers the presenter has given up; the caller holds the lock */
static int read_releases( struct client_window *win )
{
    struct presenter_release release;
    ssize_t ret;
    int fence;

    while ((ret = presenter_recv( win->socket, &release, sizeof(release), &fence, MSG_DONTWAIT )) == sizeof(release))
    {
        struct slot *slot = win->slots + release.slot;

        if (slot->state != SLOT_PRESENTED)
        {
            ERR( "%p slot %d released in state %d\n", win->hwnd, release.slot, slot->state );
            if (fence != -1) close( fence );
            continue;
        }
        slot->state = SLOT_FREE;
        slot->fence = fence;
    }
    return ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -ENODEV;
}

static int allocate_slot( struct client_window *win, struct slot *slot )
{
    AHardwareBuffer_Desc desc = { .width = win->width, .height = win->height, .layers = 1, .format = win->format };
    int ret, sockets[2], id = slot - win->slots;

    if (!desc.width || !desc.height)
    {
        int width, height;
        get_window_size( win, &width, &height );
        desc.width = width;
        desc.height = height;
    }
    desc.usage = win->usage | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

    empty_slot( win, slot );
    if ((ret = pAHardwareBuffer_allocate( &desc, &slot->buffer )))
    {
        ERR( "%p: no %ux%u buffer of format %u usage %#llx, error %d\n", win->hwnd, desc.width, desc.height,
             desc.format, (unsigned long long)desc.usage, ret );
        slot->buffer = NULL;
        return ret;
    }
    slot->generation = win->generation;
    slot->state = SLOT_FREE;

    if (socketpair( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets ) < 0) return -errno;
    ret = pAHardwareBuffer_sendHandleToUnixSocket( slot->buffer, sockets[0] );
    close( sockets[0] );
    if (ret)
    {
        close( sockets[1] );
        return ret;
    }
    return send_request( win, PRESENTER_BUFFER, id, sockets[1] );
}

/* a free buffer of the current description, a new one while there are fewer than the count, or none */
static struct slot *find_slot( struct client_window *win, int *ret )
{
    struct slot *slot, *unused = NULL, *found = NULL;
    int current = 0;

    for (slot = win->slots; slot < win->slots + PRESENTER_SLOTS; slot++)
    {
        if (slot->state != SLOT_EMPTY && slot->generation == win->generation)
        {
            current++;
            if (slot->state == SLOT_FREE && !found) found = slot;
            continue;
        }
        if (slot->state == SLOT_FREE)
        {
            empty_slot( win, slot );
            send_request( win, PRESENTER_FREE, slot - win->slots, -1 );
        }
        if (slot->state == SLOT_EMPTY && !unused) unused = slot;
    }
    *ret = 0;
    if (found || current >= win->count || !unused) return found;
    return (*ret = allocate_slot( win, unused )) ? NULL : unused;
}

static int dequeueBuffer( struct ANativeWindow *window, struct ANativeWindowBuffer **buffer, int *fence )
{
    struct client_window *win = impl_from_window( window );
    struct slot *slot;
    int ret;

    pthread_mutex_lock( &win->lock );
    for (;;)
    {
        struct pollfd pfd = { .fd = win->socket, .events = POLLIN };

        if ((ret = read_releases( win ))) break;
        if ((slot = find_slot( win, &ret )) || ret) break;
        pthread_mutex_unlock( &win->lock );
        poll( &pfd, 1, -1 );
        pthread_mutex_lock( &win->lock );
    }
    if (!ret)
    {
        slot->state = SLOT_DEQUEUED;
        *buffer = anwb_from_ahb( slot->buffer );
        *fence = slot->fence;
        slot->fence = -1;
        TRACE( "%p slot %d fence %d\n", win->hwnd, (int)(slot - win->slots), *fence );
    }
    pthread_mutex_unlock( &win->lock );
    return ret;
}

static struct slot *slot_from_buffer( struct client_window *win, struct ANativeWindowBuffer *buffer )
{
    AHardwareBuffer *ahb = pANativeWindowBuffer_getHardwareBuffer( buffer );
    struct slot *slot;

    for (slot = win->slots; slot < win->slots + PRESENTER_SLOTS; slot++)
        if (slot->buffer == ahb && slot->state == SLOT_DEQUEUED) return slot;
    ERR( "%p: buffer %p was not dequeued\n", win->hwnd, buffer );
    return NULL;
}

static int queueBuffer( struct ANativeWindow *window, struct ANativeWindowBuffer *buffer, int fence )
{
    struct client_window *win = impl_from_window( window );
    struct slot *slot;
    int ret = -EINVAL;

    pthread_mutex_lock( &win->lock );
    if ((slot = slot_from_buffer( win, buffer )))
    {
        TRACE( "%p slot %d fence %d\n", win->hwnd, (int)(slot - win->slots), fence );
        slot->state = SLOT_PRESENTED;
        win->frame++;
        ret = send_request( win, PRESENTER_PRESENT, slot - win->slots, fence );
    }
    else if (fence != -1) close( fence );
    pthread_mutex_unlock( &win->lock );
    return ret;
}

static int cancelBuffer( struct ANativeWindow *window, struct ANativeWindowBuffer *buffer, int fence )
{
    struct client_window *win = impl_from_window( window );
    struct slot *slot;

    pthread_mutex_lock( &win->lock );
    if ((slot = slot_from_buffer( win, buffer )))
    {
        slot->state = SLOT_FREE;
        slot->fence = fence;
    }
    else if (fence != -1) close( fence );
    pthread_mutex_unlock( &win->lock );
    return slot ? 0 : -EINVAL;
}

/* The operations below predate fences; the system's own drivers and loader use those above. */
static int dequeueBuffer_DEPRECATED( struct ANativeWindow *window, struct ANativeWindowBuffer **buffer )
{
    return -ENOSYS;
}

static int buffer_DEPRECATED( struct ANativeWindow *window, struct ANativeWindowBuffer *buffer )
{
    return -ENOSYS;
}

static int setSwapInterval( struct ANativeWindow *window, int interval )
{
    struct client_window *win = impl_from_window( window );

    TRACE( "%p interval %d\n", win->hwnd, interval );
    pthread_mutex_lock( &win->lock );
    win->interval = interval;
    pthread_mutex_unlock( &win->lock );
    return 0;
}

static int query( const ANativeWindow *window, int what, int *value )
{
    struct client_window *win = impl_from_window( window );
    int width, height;

    switch (what)
    {
    case NATIVE_WINDOW_WIDTH:
    case NATIVE_WINDOW_HEIGHT:
    case NATIVE_WINDOW_DEFAULT_WIDTH:
    case NATIVE_WINDOW_DEFAULT_HEIGHT:
        get_window_size( win, &width, &height );
        if (win->width && what == NATIVE_WINDOW_WIDTH) width = win->width;
        if (win->height && what == NATIVE_WINDOW_HEIGHT) height = win->height;
        *value = what == NATIVE_WINDOW_WIDTH || what == NATIVE_WINDOW_DEFAULT_WIDTH ? width : height;
        break;
    case NATIVE_WINDOW_FORMAT:
        *value = win->format;
        break;
    /* The Vulkan loader adds this minimum, less one, to the images a swap chain asked for. Windows drivers
     * make as many as were asked for, and games size their arrays by that. */
    case NATIVE_WINDOW_MIN_UNDEQUEUED_BUFFERS:
        *value = win->sizing_queue ? 1 : 2;
        break;
    case NATIVE_WINDOW_CONCRETE_TYPE:
        *value = NATIVE_WINDOW_SURFACE;
        break;
    case NATIVE_WINDOW_MAX_BUFFER_COUNT:
        *value = PRESENTER_SLOTS;
        break;
    case NATIVE_WINDOW_LAYER_COUNT:
    case NATIVE_WINDOW_IS_VALID:
        *value = 1;
        break;
    case NATIVE_WINDOW_CONSUMER_USAGE_BITS:
        *value = AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
        break;
    default:
        *value = 0;
        break;
    }
    TRACE( "%p what %d -> %d\n", win->hwnd, what, *value );
    return 0;
}

static void set_size( struct client_window *win, int width, int height )
{
    if (win->width == width && win->height == height) return;
    win->width = width;
    win->height = height;
    win->generation++;
}

static void set_format( struct client_window *win, int format )
{
    if (win->bgra && format == PF_RGBA_8888) format = PF_BGRA_8888;
    if (!format || win->format == format) return;
    win->format = format;
    win->generation++;
}

static void set_usage( struct client_window *win, uint64_t usage )
{
    if (win->usage == usage) return;
    win->usage = usage;
    win->generation++;
}

static int perform( ANativeWindow *window, int operation, ... )
{
    struct client_window *win = impl_from_window( window );
    int ret = 0, width;
    va_list args;

    TRACE( "%p operation %d\n", win->hwnd, operation );
    va_start( args, operation );
    pthread_mutex_lock( &win->lock );
    switch (operation)
    {
    case NATIVE_WINDOW_SET_USAGE:
        set_usage( win, va_arg( args, int ));
        break;
    case NATIVE_WINDOW_SET_USAGE64:
        set_usage( win, va_arg( args, uint64_t ));
        break;
    case NATIVE_WINDOW_SET_BUFFER_COUNT:
    {
        int count = va_arg( args, size_t );

        win->sizing_queue = FALSE;
        if (count > PRESENTER_SLOTS / 2) ret = -EINVAL;
        else win->count = count ? count : DEFAULT_BUFFER_COUNT;
        break;
    }
    case NATIVE_WINDOW_SET_BUFFERS_DIMENSIONS:
        width = va_arg( args, int );
        set_size( win, width, va_arg( args, int ));
        break;
    case NATIVE_WINDOW_SET_BUFFERS_GEOMETRY:
        width = va_arg( args, int );
        set_size( win, width, va_arg( args, int ));
        set_format( win, va_arg( args, int ));
        break;
    case NATIVE_WINDOW_SET_BUFFERS_FORMAT:
        set_format( win, va_arg( args, int ));
        break;
    case NATIVE_WINDOW_SET_SCALING_MODE:
        win->sizing_queue = TRUE;
        break;
    case NATIVE_WINDOW_API_CONNECT:
    case NATIVE_WINDOW_API_CONNECT_WITH_LISTENER:
    case NATIVE_WINDOW_API_DISCONNECT:
        /* the next swap chain gets buffers of its own */
        win->generation++;
        break;
    case NATIVE_WINDOW_GET_CONSUMER_USAGE64:
        *va_arg( args, uint64_t * ) = AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
        break;
    case NATIVE_WINDOW_GET_REFRESH_CYCLE_DURATION:
        *va_arg( args, int64_t * ) = 1000000000 / 60;
        break;
    case NATIVE_WINDOW_GET_NEXT_FRAME_ID:
        *va_arg( args, uint64_t * ) = win->frame + 1;
        break;
    case NATIVE_WINDOW_GET_WIDE_COLOR_SUPPORT:
    case NATIVE_WINDOW_GET_HDR_SUPPORT:
        *va_arg( args, bool * ) = false;
        break;
    /* the buffer is shown whole, upright, scaled to the window and as soon as it can be */
    case NATIVE_WINDOW_SET_CROP:
    case NATIVE_WINDOW_SET_BUFFERS_TRANSFORM:
    case NATIVE_WINDOW_SET_BUFFERS_TIMESTAMP:
    case NATIVE_WINDOW_SET_BUFFERS_USER_DIMENSIONS:
    case NATIVE_WINDOW_SET_BUFFERS_STICKY_TRANSFORM:
    case NATIVE_WINDOW_SET_BUFFERS_DATASPACE:
    case NATIVE_WINDOW_SET_SURFACE_DAMAGE:
    case NATIVE_WINDOW_SET_SHARED_BUFFER_MODE:
    case NATIVE_WINDOW_SET_AUTO_REFRESH:
    case NATIVE_WINDOW_ENABLE_FRAME_TIMESTAMPS:
    case NATIVE_WINDOW_SET_AUTO_PREROTATION:
    case NATIVE_WINDOW_SET_DEQUEUE_TIMEOUT:
    case NATIVE_WINDOW_SET_PRESENT_MODE:
        break;
    default:
        FIXME( "%p: unsupported operation %d\n", win->hwnd, operation );
        ret = -EINVAL;
        break;
    }
    pthread_mutex_unlock( &win->lock );
    va_end( args );
    return ret;
}

static void base_incRef( struct android_native_base_t *base )
{
    InterlockedIncrement( &CONTAINING_RECORD( base, struct client_window, win.common )->ref );
}

static void base_decRef( struct android_native_base_t *base )
{
    release_client_window( &CONTAINING_RECORD( base, struct client_window, win.common )->win );
}

struct ANativeWindow *create_client_window( HWND hwnd )
{
    struct client_window *win;
    unsigned int i;

    if (!(win = calloc( 1, sizeof(*win) ))) return NULL;
    win->win.common.magic             = ANDROID_NATIVE_WINDOW_MAGIC;
    win->win.common.version           = sizeof(ANativeWindow);
    win->win.common.incRef            = base_incRef;
    win->win.common.decRef            = base_decRef;
    win->win.setSwapInterval          = setSwapInterval;
    win->win.dequeueBuffer_DEPRECATED = dequeueBuffer_DEPRECATED;
    win->win.lockBuffer_DEPRECATED    = buffer_DEPRECATED;
    win->win.queueBuffer_DEPRECATED   = buffer_DEPRECATED;
    win->win.cancelBuffer_DEPRECATED  = buffer_DEPRECATED;
    win->win.query                    = query;
    win->win.perform                  = perform;
    win->win.dequeueBuffer            = dequeueBuffer;
    win->win.queueBuffer              = queueBuffer;
    win->win.cancelBuffer             = cancelBuffer;
    win->ref = 1;
    win->hwnd = hwnd;
    win->count = DEFAULT_BUFFER_COUNT;
    win->format = PF_RGBA_8888;
    win->interval = 1;
    pthread_mutex_init( &win->lock, NULL );
    for (i = 0; i < PRESENTER_SLOTS; i++) win->slots[i].fence = -1;

    win->socket = socket( AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0 );
    if (connect( win->socket, (const struct sockaddr *)&presenter_addr, PRESENTER_ADDR_LEN ) < 0 ||
        send_request( win, PRESENTER_OPEN, HandleToLong( hwnd ), -1 ))
    {
        ERR( "%p: no connection to the presenter: %s\n", hwnd, strerror( errno ));
        close( win->socket );
        free( win );
        return NULL;
    }
    ioctl_create_client_view( hwnd );
    TRACE( "%p -> %p\n", hwnd, win );
    return &win->win;
}

struct ANativeWindow *grab_client_window( struct ANativeWindow *window )
{
    if (window) InterlockedIncrement( &impl_from_window( window )->ref );
    return window;
}

void release_client_window( struct ANativeWindow *window )
{
    struct client_window *win = impl_from_window( window );
    unsigned int i;

    if (InterlockedDecrement( &win->ref ) > 0) return;

    TRACE( "%p %p\n", win, win->hwnd );
    for (i = 0; i < PRESENTER_SLOTS; i++) empty_slot( win, win->slots + i );
    close( win->socket );
    pthread_mutex_destroy( &win->lock );
    free( win );
}

/* The Vulkan loader asks for RGBA buffers for BGRA images too, which shows red and blue swapped */
void set_client_window_bgra( struct ANativeWindow *window, BOOL bgra )
{
    struct client_window *win = impl_from_window( window );

    pthread_mutex_lock( &win->lock );
    win->bgra = bgra;
    pthread_mutex_unlock( &win->lock );
}
