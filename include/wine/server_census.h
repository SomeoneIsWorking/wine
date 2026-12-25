/*
 * Counts of the requests made to the Wine server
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

#ifndef __WINE_WINE_SERVER_CENSUS_H
#define __WINE_WINE_SERVER_CENSUS_H

/* When WINE_SERVER_CENSUS names a folder, every process and the server itself keep one file there
 * mapped, so the counts can be read at any time and outlive a process that is killed.
 * tools/server_census.py reads them. */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define SERVER_CENSUS_MAGIC     0x31534e4353455257ull  /* "WRESCNS1" */
#define SERVER_CENSUS_REQUESTS  512

/* The last places count what a client's select requests were for. */
enum server_census_select
{
    SERVER_CENSUS_SELECT_POLL = SERVER_CENSUS_REQUESTS - 8,  /* only look for a call queued to the thread */
    SERVER_CENSUS_SELECT_SLEEP,                              /* sleep until one comes */
    SERVER_CENSUS_SELECT_SUSPEND,                            /* the thread was suspended */
    SERVER_CENSUS_SELECT_ONE,                                /* wait for one object */
    SERVER_CENSUS_SELECT_SEVERAL,
    SERVER_CENSUS_SELECT_OTHER,
};

struct server_census
{
    uint64_t magic;
    uint32_t protocol;    /* SERVER_PROTOCOL_VERSION, which gives the requests their names */
    uint32_t is_server;
    uint64_t pid;
    uint64_t start;       /* times are CLOCK_MONOTONIC, in ns */
    uint64_t ready;       /* when the program's own code was about to run */
    uint64_t last;        /* when the last request was over */
    char     name[256];
    struct
    {
        uint64_t count;   /* a client counts a request before it is sent, the server once it is read */
        uint64_t time;    /* a client's from sending to having the reply, the server's handling it */
        uint64_t longest;
    } requests[SERVER_CENSUS_REQUESTS];
};

static inline uint64_t server_census_time(void)
{
    struct timespec ts;

    clock_gettime( CLOCK_MONOTONIC, &ts );
    return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static inline struct server_census *server_census_open( const char *name, unsigned int protocol, int is_server )
{
    const char *dir = getenv( "WINE_SERVER_CENSUS" );
    uint64_t now = server_census_time();
    struct server_census *census;
    char path[1024];
    int fd;

    if (!dir || !dir[0]) return NULL;
    if (snprintf( path, sizeof(path), "%s/%020llu-%d", dir, (unsigned long long)now, (int)getpid() ) >= sizeof(path))
        return NULL;
    if ((fd = open( path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600 )) == -1) return NULL;
    census = MAP_FAILED;
    if (!ftruncate( fd, sizeof(*census) ))
        census = mmap( NULL, sizeof(*census), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0 );
    close( fd );
    if (census == MAP_FAILED) return NULL;

    census->protocol  = protocol;
    census->is_server = is_server;
    census->pid       = getpid();
    census->start     = now;
    if (name) snprintf( census->name, sizeof(census->name), "%s", name );
    __atomic_store_n( &census->magic, SERVER_CENSUS_MAGIC, __ATOMIC_RELEASE );
    return census;
}

static inline void server_census_note( struct server_census *census, unsigned int place )
{
    __atomic_fetch_add( &census->requests[place].count, 1, __ATOMIC_RELAXED );
}

static inline uint64_t server_census_begin( struct server_census *census, unsigned int req )
{
    if (req < SERVER_CENSUS_REQUESTS) __atomic_fetch_add( &census->requests[req].count, 1, __ATOMIC_RELAXED );
    return server_census_time();
}

static inline void server_census_end( struct server_census *census, unsigned int req, uint64_t begin )
{
    uint64_t now = server_census_time(), time = now - begin, longest;

    if (req >= SERVER_CENSUS_REQUESTS) return;
    __atomic_fetch_add( &census->requests[req].time, time, __ATOMIC_RELAXED );
    __atomic_store_n( &census->last, now, __ATOMIC_RELAXED );
    longest = __atomic_load_n( &census->requests[req].longest, __ATOMIC_RELAXED );
    while (longest < time && !__atomic_compare_exchange_n( &census->requests[req].longest, &longest, time, 1,
                                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED )) /* nothing */;
}

#endif /* __WINE_WINE_SERVER_CENSUS_H */
