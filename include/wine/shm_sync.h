/*
 * In-process synchronization objects in memory shared by the server and its clients
 *
 * Copyright (C) 2026 Barış Hamil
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

/* Stands in for /dev/ntsync where the kernel has none. The server creates the objects; signalling one that
 * nobody waits for and taking one that is signalled are an atomic operation each. All accesses that decide
 * whether to sleep or to wake are sequentially consistent: a waiter announces itself, then looks at the
 * object; a signaller changes the object, then looks for waiters. */

#ifndef __WINE_SHM_SYNC_H
#define __WINE_SHM_SYNC_H

#include <limits.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SHM_SYNC_MAX_OBJECTS  (1 << 20)
#define SHM_SYNC_ARENA_SIZE   ((size_t)SHM_SYNC_MAX_OBJECTS * sizeof(struct shm_sync))
#define SHM_SYNC_BLOCKS       4

enum shm_sync_type
{
    SHM_SYNC_AUTO_EVENT,
    SHM_SYNC_MANUAL_EVENT,
    SHM_SYNC_SEMAPHORE,
    SHM_SYNC_MUTEX,
};

#define SHM_SYNC_LOCKED     0x80000000u  /* low half: a wait for all objects looks at this one */
#define SHM_SYNC_ABANDONED  0x80000000u  /* high half of a mutex without an owner */

/* The low half of the state is what a thread waiting for this object alone sleeps on:
 *   event       signaled                high half unused
 *   semaphore   count                   high half unused
 *   mutex       owner's thread id       recursion count, or SHM_SYNC_ABANDONED
 * The first object of the arena is never handed out; its block_seq serves waits that found no free block. */
struct shm_sync
{
    uint64_t state;
    uint32_t waiters;                  /* threads that wait for this object alone */
    uint32_t pulses;                   /* pulses of a manual event */
    uint32_t blocks[SHM_SYNC_BLOCKS];  /* alert objects of threads that wait for several objects */
    uint32_t overflow;                 /* such threads that found no free block */
    uint32_t block_seq;                /* in a thread's alert object: what that thread sleeps on */
    int32_t  refs;                     /* the server's reference and one for each client's */
    uint32_t type;                     /* enum shm_sync_type */
    uint32_t max;                      /* highest count of a semaphore */
    uint32_t pad[3];
};

_Static_assert( sizeof(struct shm_sync) == 64, "one object is one cache line" );

static inline uint32_t shm_sync_low( uint64_t state ) { return (uint32_t)state; }
static inline uint32_t shm_sync_high( uint64_t state ) { return (uint32_t)(state >> 32); }
static inline uint64_t shm_sync_state( uint32_t high, uint32_t low ) { return ((uint64_t)high << 32) | low; }

static inline uint32_t *shm_sync_futex( struct shm_sync *sync )
{
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    return (uint32_t *)&sync->state + 1;
#else
    return (uint32_t *)&sync->state;
#endif
}

static inline void shm_sync_futex_wake( uint32_t *addr, int count )
{
    syscall( __NR_futex, addr, FUTEX_WAKE, count, NULL, NULL, 0 );
}

/* the state while no wait for all objects holds it; those hold it for a few instructions */
static inline uint64_t shm_sync_load( struct shm_sync *sync )
{
    unsigned int spins = 0;
    uint64_t state;

    while (shm_sync_low( state = __atomic_load_n( &sync->state, __ATOMIC_SEQ_CST ) ) & SHM_SYNC_LOCKED)
        if (++spins > 64) sched_yield();
    return state;
}

static inline int shm_sync_cas( struct shm_sync *sync, uint64_t *expected, uint64_t state )
{
    return __atomic_compare_exchange_n( &sync->state, expected, state, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST );
}

static inline void shm_sync_wake( struct shm_sync *arena, struct shm_sync *sync, int count )
{
    unsigned int i;

    if (__atomic_load_n( &sync->waiters, __ATOMIC_SEQ_CST )) shm_sync_futex_wake( shm_sync_futex( sync ), count );
    for (i = 0; i < SHM_SYNC_BLOCKS; i++)
    {
        uint32_t block = __atomic_load_n( &sync->blocks[i], __ATOMIC_SEQ_CST );
        if (!block) continue;
        __atomic_add_fetch( &arena[block].block_seq, 1, __ATOMIC_SEQ_CST );
        shm_sync_futex_wake( &arena[block].block_seq, INT_MAX );
    }
    if (__atomic_load_n( &sync->overflow, __ATOMIC_SEQ_CST ))
    {
        __atomic_add_fetch( &arena->block_seq, 1, __ATOMIC_SEQ_CST );
        shm_sync_futex_wake( &arena->block_seq, INT_MAX );
    }
}

static inline int shm_sync_has_waiters( struct shm_sync *sync )
{
    unsigned int i;

    for (i = 0; i < SHM_SYNC_BLOCKS; i++)
        if (__atomic_load_n( &sync->blocks[i], __ATOMIC_SEQ_CST )) return 1;
    return __atomic_load_n( &sync->waiters, __ATOMIC_SEQ_CST ) || __atomic_load_n( &sync->overflow, __ATOMIC_SEQ_CST );
}

/* returns the previous state */
static inline int shm_sync_set_event( struct shm_sync *arena, struct shm_sync *sync )
{
    uint64_t state = shm_sync_load( sync );

    while (!shm_sync_cas( sync, &state, 1 )) state = shm_sync_load( sync );
    shm_sync_wake( arena, sync, sync->type == SHM_SYNC_MANUAL_EVENT ? INT_MAX : 1 );
    return shm_sync_low( state );
}

static inline int shm_sync_reset_event( struct shm_sync *sync )
{
    uint64_t state = shm_sync_load( sync );

    while (!shm_sync_cas( sync, &state, 0 )) state = shm_sync_load( sync );
    return shm_sync_low( state );
}

/* leaves a mutex of a thread that ended to the next that waits for it */
static inline void shm_sync_abandon_mutex( struct shm_sync *arena, struct shm_sync *sync, uint32_t owner )
{
    uint64_t state = shm_sync_load( sync );

    do
    {
        if (shm_sync_low( state ) & SHM_SYNC_LOCKED) state = shm_sync_load( sync );
        if (shm_sync_low( state ) != owner) return;
    } while (!shm_sync_cas( sync, &state, shm_sync_state( SHM_SYNC_ABANDONED, 0 ) ));
    shm_sync_wake( arena, sync, 1 );
}

#endif /* __WINE_SHM_SYNC_H */
