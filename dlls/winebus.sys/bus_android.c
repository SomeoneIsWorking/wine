/*
 * Controllers of the Android activity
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
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ddk/hidtypes.h"
#include "ddk/hidsdi.h"
#include "hidusage.h"

#include "wine/debug.h"
#include "wine/hid.h"
#include "wine/unixlib.h"

#include "unix_private.h"

#ifdef __ANDROID__

WINE_DEFAULT_DEBUG_CHANNEL(hid);

/* Only the activity in front is told what controllers do, so it listens on this socket in the prefix
 * (WineActivity.java) and sends each controller's whole state; rumble goes back to it. */
#define PADS_SOCKET ".android-pads"

enum pad_message_type
{
    PAD_ADDED = 1,
    PAD_REMOVED = 2,
    PAD_STATE = 3,
    PAD_RUMBLE = 4,
};

/* little endian on the wire, as every Android is; WineActivity.Pads writes and reads the same */
struct pad_message
{
    INT32 type;
    INT32 id;
    UINT32 buttons;   /* the bits of enum pad_button; for PAD_RUMBLE the duration in ms */
    INT16 axes[6];    /* left x, y, right x, y, triggers; up is positive; for PAD_RUMBLE the two motors */
};
C_ASSERT( sizeof(struct pad_message) == 24 );

/* The bits are the numbers of the report's buttons. */
enum pad_button
{
    PAD_BUTTON_DPAD_UP = 10,
    PAD_BUTTON_DPAD_RIGHT = 11,
    PAD_BUTTON_DPAD_DOWN = 12,
    PAD_BUTTON_DPAD_LEFT = 13,
    PAD_BUTTON_COUNT = 17,
};

struct android_device
{
    struct unix_device unix_device;
    INT32 id;
    UINT32 buttons;
    BOOL started;
};

static pthread_mutex_t pads_cs = PTHREAD_MUTEX_INITIALIZER;
static struct list event_queue = LIST_INIT( event_queue );
static struct list device_list = LIST_INIT( device_list );
static int quit_pipe[2] = {-1, -1};
static int activity_fd = -1;

static inline struct android_device *impl_from_unix_device( struct unix_device *iface )
{
    return CONTAINING_RECORD( iface, struct android_device, unix_device );
}

static struct android_device *find_device( INT32 id )
{
    struct android_device *impl;

    LIST_FOR_EACH_ENTRY( impl, &device_list, struct android_device, unix_device.entry )
        if (impl->id == id) return impl;
    return NULL;
}

static void android_device_destroy( struct unix_device *iface )
{
}

static NTSTATUS android_device_start( struct unix_device *iface )
{
    pthread_mutex_lock( &pads_cs );
    impl_from_unix_device( iface )->started = TRUE;
    pthread_mutex_unlock( &pads_cs );
    return STATUS_SUCCESS;
}

static void android_device_stop( struct unix_device *iface )
{
    pthread_mutex_lock( &pads_cs );
    impl_from_unix_device( iface )->started = FALSE;
    list_remove( &iface->entry );
    pthread_mutex_unlock( &pads_cs );
}

static NTSTATUS android_device_haptics_start( struct unix_device *iface, UINT duration_ms,
                                              USHORT rumble_intensity, USHORT buzz_intensity,
                                              USHORT left_intensity, USHORT right_intensity )
{
    struct pad_message message = {.type = PAD_RUMBLE, .id = impl_from_unix_device( iface )->id};

    message.buttons = duration_ms;
    message.axes[0] = rumble_intensity;
    message.axes[1] = buzz_intensity;

    pthread_mutex_lock( &pads_cs );
    if (activity_fd != -1) send( activity_fd, &message, sizeof(message), MSG_NOSIGNAL | MSG_DONTWAIT );
    pthread_mutex_unlock( &pads_cs );
    return STATUS_SUCCESS;
}

static NTSTATUS android_device_haptics_stop( struct unix_device *iface )
{
    return android_device_haptics_start( iface, 0, 0, 0, 0, 0 );
}

static NTSTATUS android_device_physical_device_control( struct unix_device *iface, USAGE control )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS android_device_physical_device_set_gain( struct unix_device *iface, BYTE percent )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS android_device_physical_effect_control( struct unix_device *iface, BYTE index,
                                                        USAGE control, BYTE iterations )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS android_device_physical_effect_update( struct unix_device *iface, BYTE index,
                                                       struct effect_params *params )
{
    return STATUS_NOT_SUPPORTED;
}

static const struct hid_device_vtbl android_device_vtbl =
{
    android_device_destroy,
    android_device_start,
    android_device_stop,
    android_device_haptics_start,
    android_device_haptics_stop,
    android_device_physical_device_control,
    android_device_physical_device_set_gain,
    android_device_physical_effect_control,
    android_device_physical_effect_update,
};

static void set_report( struct unix_device *iface, const struct pad_message *message )
{
    LONG x = !!(message->buttons & (1 << PAD_BUTTON_DPAD_RIGHT)) - !!(message->buttons & (1 << PAD_BUTTON_DPAD_LEFT));
    LONG y = !!(message->buttons & (1 << PAD_BUTTON_DPAD_DOWN)) - !!(message->buttons & (1 << PAD_BUTTON_DPAD_UP));
    int i;

    for (i = 0; i < ARRAY_SIZE(message->axes); i++) hid_device_set_abs_axis( iface, i, message->axes[i] );
    for (i = 0; i < PAD_BUTTON_COUNT; i++) hid_device_set_button( iface, i, (message->buttons >> i) & 1 );
    hid_device_set_hatswitch_x( iface, 0, x );
    hid_device_set_hatswitch_y( iface, 0, y );
}

static BOOL build_report_descriptor( struct unix_device *iface )
{
    static const USAGE_AND_PAGE usage = {.UsagePage = HID_USAGE_PAGE_GENERIC, .Usage = HID_USAGE_GENERIC_GAMEPAD};

    return hid_device_begin_report_descriptor( iface, &usage ) && hid_device_add_gamepad( iface ) &&
           hid_device_add_haptics( iface ) && hid_device_end_report_descriptor( iface );
}

static void add_device( INT32 id )
{
    /* an Xbox 360 controller, the one every game knows */
    struct device_desc desc =
    {
        .vid = 0x045e,
        .pid = 0x028e,
        .version = 0x0114,
        .interface = -1,
        .bus_id = -1,
        .is_gamepad = TRUE,
        .index = id,
        .parent = {'/','b','u','s','/','a','n','d','r','o','i','d',0},
        .manufacturer = {'M','i','c','r','o','s','o','f','t',0},
        .product = {'C','o','n','t','r','o','l','l','e','r',0},
    };
    static const struct pad_message released;
    struct android_device *impl;

    if (find_device( id )) return;
    if (!(impl = hid_device_create( &android_device_vtbl, sizeof(*impl) ))) return;
    list_add_tail( &device_list, &impl->unix_device.entry );
    impl->id = id;
    if (!build_report_descriptor( &impl->unix_device ))
    {
        list_remove( &impl->unix_device.entry );
        impl->unix_device.vtbl->destroy( &impl->unix_device );
        return;
    }
    set_report( &impl->unix_device, &released );
    TRACE( "controller %d, desc %s\n", (int)id, debugstr_device_desc( &desc ) );
    bus_event_queue_device_created( &event_queue, &impl->unix_device, &desc );
}

static void process_message( const struct pad_message *message )
{
    struct android_device *impl;
    struct hid_device_state *state;

    if (message->type == PAD_ADDED)
    {
        add_device( message->id );
        return;
    }
    if (!(impl = find_device( message->id ))) return;
    if (message->type == PAD_REMOVED)
        bus_event_queue_device_removed( &event_queue, &impl->unix_device );
    else if (message->type == PAD_STATE && impl->started)
    {
        state = &impl->unix_device.hid_device_state;
        set_report( &impl->unix_device, message );
        bus_event_queue_input_report( &event_queue, &impl->unix_device, state->report_buf, state->report_len );
    }
}

static int connect_activity(void)
{
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    const char *prefix = getenv( "WINEPREFIX" );
    int fd;

    if (!prefix || snprintf( addr.sun_path, sizeof(addr.sun_path), "%s/" PADS_SOCKET, prefix ) >= sizeof(addr.sun_path))
        return -1;
    if ((fd = socket( AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0 )) == -1) return -1;
    if (!connect( fd, (struct sockaddr *)&addr, sizeof(addr) )) return fd;
    close( fd );
    return -1;
}

static void disconnect_activity(void)
{
    struct android_device *impl;

    LIST_FOR_EACH_ENTRY( impl, &device_list, struct android_device, unix_device.entry )
        bus_event_queue_device_removed( &event_queue, &impl->unix_device );
    close( activity_fd );
    activity_fd = -1;
}

NTSTATUS android_bus_init( void *args )
{
    if (pipe( quit_pipe )) return STATUS_UNSUCCESSFUL;
    return STATUS_SUCCESS;
}

NTSTATUS android_bus_wait( void *args )
{
    static struct pad_message message;
    static size_t received;
    struct bus_event *result = args;
    struct pollfd pfd[2];
    ssize_t ret;
    BOOL found;

    /* cleanup previously returned event */
    bus_event_cleanup( result );

    for (;;)
    {
        pthread_mutex_lock( &pads_cs );
        found = bus_event_queue_pop( &event_queue, result );
        if (!found && activity_fd == -1)
        {
            received = 0;
            activity_fd = connect_activity();
        }
        pthread_mutex_unlock( &pads_cs );
        if (found) return STATUS_PENDING;

        pfd[0].fd = quit_pipe[0];
        pfd[1].fd = activity_fd;
        pfd[0].events = pfd[1].events = POLLIN;
        pfd[0].revents = pfd[1].revents = 0;
        /* a prefix used without the activity is asked for it again now and then */
        if (poll( pfd, activity_fd == -1 ? 1 : 2, activity_fd == -1 ? 1000 : -1 ) <= 0) continue;
        if (pfd[0].revents) break;
        if (!pfd[1].revents) continue;

        ret = recv( activity_fd, (char *)&message + received, sizeof(message) - received, 0 );
        if (ret == -1 && errno == EINTR) continue;
        pthread_mutex_lock( &pads_cs );
        if (ret <= 0) disconnect_activity();
        else if ((received += ret) == sizeof(message))
        {
            process_message( &message );
            received = 0;
        }
        pthread_mutex_unlock( &pads_cs );
    }

    TRACE( "main loop exiting\n" );
    bus_event_queue_destroy( &event_queue );
    if (activity_fd != -1) close( activity_fd );
    activity_fd = -1;
    close( quit_pipe[0] );
    close( quit_pipe[1] );
    quit_pipe[0] = quit_pipe[1] = -1;
    return STATUS_SUCCESS;
}

NTSTATUS android_bus_stop( void *args )
{
    if (quit_pipe[1] != -1) write( quit_pipe[1], "q", 1 );
    return STATUS_SUCCESS;
}

#else

NTSTATUS android_bus_init( void *args )
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS android_bus_wait( void *args )
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS android_bus_stop( void *args )
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* __ANDROID__ */
