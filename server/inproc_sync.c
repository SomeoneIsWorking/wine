/*
 * In-process synchronization primitives
 *
 * Copyright (C) 2021-2022 Elizabeth Figura for CodeWeavers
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

#include "config.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "ntstatus.h"
#include "winternl.h"

#include "file.h"
#include "handle.h"
#include "request.h"
#include "thread.h"
#include "user.h"

#ifdef HAVE_LINUX_NTSYNC_H
# include <linux/ntsync.h>
#endif

#ifdef __linux__

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "wine/shm_sync.h"

/* where the kernel has no ntsync, objects live here and the "fd" of one is its index */
static struct shm_sync *shm_arena;

static int create_shm_arena(void)
{
    int fd = syscall( __NR_memfd_create, "wine-sync", 1 /* MFD_CLOEXEC */ );

    if (fd == -1) return -1;
    if (ftruncate( fd, SHM_SYNC_ARENA_SIZE ) ||
        (shm_arena = mmap( NULL, SHM_SYNC_ARENA_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 )) == MAP_FAILED)
    {
        shm_arena = NULL;
        close( fd );
        return -1;
    }
    return fd;
}

int get_inproc_device_fd(void)
{
    static int fd = -2;

    if (fd != -2) return fd;
#ifdef NTSYNC_IOC_EVENT_READ
    fd = open( "/dev/ntsync", O_CLOEXEC | O_RDONLY );
#endif
    if (fd < 0) fd = create_shm_arena();
    return fd;
}

/* objects the server let go of: free ones, and ones a client still holds */
static struct { int *index; unsigned int count, size; } shm_free, shm_held;
static unsigned int shm_used = 1;  /* the first object is the arena's own */
static unsigned int shm_sweep_at = 256;

static int add_shm_index( int index, int held )
{
    unsigned int size = held ? shm_held.size : shm_free.size, count = held ? shm_held.count : shm_free.count;
    int *ptr = held ? shm_held.index : shm_free.index;

    if (count == size)
    {
        size = size ? size * 2 : 1024;
        if (!(ptr = realloc( ptr, size * sizeof(*ptr) ))) return 0;  /* the object is lost */
    }
    ptr[count++] = index;
    if (held) { shm_held.index = ptr; shm_held.size = size; shm_held.count = count; }
    else { shm_free.index = ptr; shm_free.size = size; shm_free.count = count; }
    return 1;
}

/* frees the objects that clients have let go of since */
static void sweep_shm_held(void)
{
    unsigned int i, count = 0;

    for (i = 0; i < shm_held.count; i++)
    {
        int index = shm_held.index[i];
        if (__atomic_load_n( &shm_arena[index].refs, __ATOMIC_ACQUIRE )) shm_held.index[count++] = index;
        else add_shm_index( index, 0 );
    }
    shm_held.count = count;
    shm_sweep_at = max( 256, count * 2 );
}

static int alloc_shm_sync( enum shm_sync_type type, uint64_t state, unsigned int max )
{
    struct shm_sync *sync;
    int index;

    if (shm_held.count >= shm_sweep_at) sweep_shm_held();
    if (shm_free.count) index = shm_free.index[--shm_free.count];
    else if (shm_used < SHM_SYNC_MAX_OBJECTS) index = shm_used++;
    else
    {
        errno = EMFILE;
        return -1;
    }

    sync = &shm_arena[index];
    memset( sync, 0, sizeof(*sync) );
    sync->type  = type;
    sync->max   = max;
    sync->refs  = 1;
    __atomic_store_n( &sync->state, state, __ATOMIC_SEQ_CST );
    return index;
}

static int create_event_obj( int manual, int signaled )
{
#ifdef NTSYNC_IOC_EVENT_READ
    struct ntsync_event_args args = {.signaled = signaled, .manual = manual};
    if (!shm_arena) return ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_EVENT, &args );
#endif
    return alloc_shm_sync( manual ? SHM_SYNC_MANUAL_EVENT : SHM_SYNC_AUTO_EVENT, !!signaled, 0 );
}

static int create_mutex_obj( thread_id_t owner, unsigned int count )
{
#ifdef NTSYNC_IOC_EVENT_READ
    struct ntsync_mutex_args args = {.owner = owner, .count = count};
    if (!shm_arena) return ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_MUTEX, &args );
#endif
    return alloc_shm_sync( SHM_SYNC_MUTEX, shm_sync_state( count, owner ), 0 );
}

static int create_semaphore_obj( unsigned int initial, unsigned int max )
{
#ifdef NTSYNC_IOC_EVENT_READ
    struct ntsync_sem_args args = {.count = initial, .max = max};
    if (!shm_arena) return ioctl( get_inproc_device_fd(), NTSYNC_IOC_CREATE_SEM, &args );
#endif
    return alloc_shm_sync( SHM_SYNC_SEMAPHORE, initial, max );
}

static void close_sync_obj( int fd )
{
    if (fd == -1) return;
    if (!shm_arena) close( fd );
    else if (!__atomic_sub_fetch( &shm_arena[fd].refs, 1, __ATOMIC_ACQ_REL )) add_shm_index( fd, 0 );
    else add_shm_index( fd, 1 );
}

struct inproc_sync
{
    struct object          obj;  /* object header */
    enum inproc_sync_type  type;
    int                    fd;
    struct list            entry;
};

static struct list inproc_mutexes = LIST_INIT( inproc_mutexes );

static void inproc_sync_dump( struct object *obj, int verbose );
static int inproc_sync_signal( struct object *obj, unsigned int access, int signal );
static void inproc_sync_destroy( struct object *obj );

static const struct object_ops inproc_sync_ops =
{
    .size    = sizeof(struct inproc_sync),
    .type    = &no_type,
    .dump    = inproc_sync_dump,
    .signal  = inproc_sync_signal,
    .destroy = inproc_sync_destroy,
};

int get_inproc_sync_fd( struct inproc_sync *sync )
{
    if (!sync) return -1;
    return sync->fd;
}

int share_inproc_sync( int fd )
{
    if (!shm_arena) return 0;
    __atomic_add_fetch( &shm_arena[fd].refs, 1, __ATOMIC_ACQ_REL );
    return fd;
}

struct inproc_sync *create_inproc_internal_sync( int manual, int signaled )
{
    struct inproc_sync *event;

    if (!(event = alloc_object( &inproc_sync_ops ))) return NULL;
    event->type = INPROC_SYNC_INTERNAL;
    event->fd   = create_event_obj( manual, signaled );
    list_init( &event->entry );

    if (event->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( event );
        return NULL;
    }
    return event;
}

struct inproc_sync *create_inproc_event_sync( int manual, int signaled )
{
    struct inproc_sync *event;

    if (!(event = alloc_object( &inproc_sync_ops ))) return NULL;
    event->type = INPROC_SYNC_EVENT;
    event->fd   = create_event_obj( manual, signaled );
    list_init( &event->entry );

    if (event->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( event );
        return NULL;
    }
    return event;
}

struct inproc_sync *create_inproc_mutex_sync( thread_id_t owner, unsigned int count )
{
    struct inproc_sync *mutex;

    if (!(mutex = alloc_object( &inproc_sync_ops ))) return NULL;
    mutex->type = INPROC_SYNC_MUTEX;
    mutex->fd   = create_mutex_obj( owner, count );
    list_add_tail( &inproc_mutexes, &mutex->entry );

    if (mutex->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( mutex );
        return NULL;
    }
    return mutex;
}

struct inproc_sync *create_inproc_semaphore_sync( unsigned int initial, unsigned int max )
{
    struct inproc_sync *sem;

    if (!(sem = alloc_object( &inproc_sync_ops ))) return NULL;
    sem->type = INPROC_SYNC_SEMAPHORE;
    sem->fd   = create_semaphore_obj( initial, max );
    list_init( &sem->entry );

    if (sem->fd == -1)
    {
        set_error( STATUS_TOO_MANY_OPENED_FILES );
        release_object( sem );
        return NULL;
    }
    return sem;
}

static void inproc_sync_dump( struct object *obj, int verbose )
{
    struct inproc_sync *sync = (struct inproc_sync *)obj;
    assert( obj->ops == &inproc_sync_ops );
    fprintf( stderr, "Inproc sync type=%d, fd=%d\n", sync->type, sync->fd );
}

void signal_inproc_sync( struct inproc_sync *sync )
{
    if (debug_level) fprintf( stderr, "set_inproc_event %d\n", sync->fd );
    if (shm_arena)
    {
        shm_sync_set_event( shm_arena, &shm_arena[sync->fd] );
        return;
    }
#ifdef NTSYNC_IOC_EVENT_READ
    {
        __u32 count;
        ioctl( sync->fd, NTSYNC_IOC_EVENT_SET, &count );
    }
#endif
}

void reset_inproc_sync( struct inproc_sync *sync )
{
    if (debug_level) fprintf( stderr, "reset_inproc_event %d\n", sync->fd );
    if (shm_arena)
    {
        shm_sync_reset_event( &shm_arena[sync->fd] );
        return;
    }
#ifdef NTSYNC_IOC_EVENT_READ
    {
        __u32 count;
        ioctl( sync->fd, NTSYNC_IOC_EVENT_RESET, &count );
    }
#endif
}

static int inproc_sync_signal( struct object *obj, unsigned int access, int signal )
{
    struct inproc_sync *sync = (struct inproc_sync *)obj;
    assert( obj->ops == &inproc_sync_ops );

    assert( sync->type == INPROC_SYNC_INTERNAL || sync->type == INPROC_SYNC_EVENT ); /* never called for mutex / semaphore */
    assert( signal == 0 || signal == 1 ); /* never called from signal_object */

    if (signal) signal_inproc_sync( sync );
    else reset_inproc_sync( sync );
    return 1;
}

static void inproc_sync_destroy( struct object *obj )
{
    struct inproc_sync *sync = (struct inproc_sync *)obj;
    assert( obj->ops == &inproc_sync_ops );
    list_remove( &sync->entry );
    close_sync_obj( sync->fd );
}

void abandon_inproc_mutexes( thread_id_t tid )
{
    struct inproc_sync *mutex;

    LIST_FOR_EACH_ENTRY( mutex, &inproc_mutexes, struct inproc_sync, entry )
    {
        if (shm_arena) shm_sync_abandon_mutex( shm_arena, &shm_arena[mutex->fd], tid );
#ifdef NTSYNC_IOC_EVENT_READ
        else ioctl( mutex->fd, NTSYNC_IOC_MUTEX_KILL, &tid );
#endif
    }
}

static int get_obj_inproc_sync( struct object *obj, int *type )
{
    struct object *sync;
    int fd = -1;

    if (!(sync = get_obj_sync( obj ))) return -1;
    if (sync->ops == &inproc_sync_ops)
    {
        struct inproc_sync *inproc = (struct inproc_sync *)sync;
        *type = inproc->type;
        fd = inproc->fd;
    }

    release_object( sync );
    return fd;
}

#else /* __linux__ */

int get_inproc_device_fd(void)
{
    return -1;
}

int get_inproc_sync_fd( struct inproc_sync *sync )
{
    return -1;
}

int share_inproc_sync( int fd )
{
    return 0;
}

struct inproc_sync *create_inproc_internal_sync( int manual, int signaled )
{
    return NULL;
}

struct inproc_sync *create_inproc_event_sync( int manual, int signaled )
{
    return NULL;
}

struct inproc_sync *create_inproc_mutex_sync( thread_id_t owner, unsigned int count )
{
    return NULL;
}

struct inproc_sync *create_inproc_semaphore_sync( unsigned int initial, unsigned int max )
{
    return NULL;
}

void signal_inproc_sync( struct inproc_sync *sync )
{
}

void reset_inproc_sync( struct inproc_sync *sync )
{
}

void abandon_inproc_mutexes( thread_id_t tid )
{
}

static int get_obj_inproc_sync( struct object *obj, int *type )
{
    return -1;
}

#endif /* __linux__ */

DECL_HANDLER(get_inproc_sync_fd)
{
    struct object *obj;
    int fd;

    if (!(obj = get_handle_obj( current->process, req->handle, 0, NULL ))) return;

    reply->access = get_handle_access( current->process, req->handle );

    if ((fd = get_obj_inproc_sync( obj, &reply->type )) < 0) set_error( STATUS_NOT_IMPLEMENTED );
    else if (!(reply->shm_index = share_inproc_sync( fd ))) send_client_fd( current->process, fd, req->handle );

    release_object( obj );
}
