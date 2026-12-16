/*
 * Slots for the buffers a native window hands out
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

#ifndef __WINE_ANDROID_BUFFER_CACHE_H
#define __WINE_ANDROID_BUFFER_CACHE_H

#include <string.h>

/* a BufferQueue's slot count: a Vulkan swapchain holds every buffer it can dequeue at once */
#define BUFFER_CACHE_SIZE 64

/* A buffer keeps its id while it stays in its slot; a full cache evicts the least recently used. */
struct buffer_cache
{
    void *buffers[BUFFER_CACHE_SIZE];
    int   lru[BUFFER_CACHE_SIZE];
};

static inline void buffer_cache_init( struct buffer_cache *cache )
{
    unsigned int i;

    memset( cache->buffers, 0, sizeof(cache->buffers) );
    for (i = 0; i < BUFFER_CACHE_SIZE; i++) cache->lru[i] = -1;
}

static inline void buffer_cache_touch( struct buffer_cache *cache, int index )
{
    unsigned int i;

    for (i = 0; i < BUFFER_CACHE_SIZE - 1; i++)
    {
        if (cache->lru[i] == index) break;
        if (cache->lru[i] == -1) break;
    }
    memmove( cache->lru + 1, cache->lru, i * sizeof(cache->lru[0]) );
    cache->lru[0] = index;
}

/* Returns the buffer's id; *evicted is the buffer whose slot it took, which the caller releases. */
static inline int buffer_cache_register( struct buffer_cache *cache, void *buffer, int *is_new, void **evicted )
{
    unsigned int i;

    *is_new = 0;
    *evicted = NULL;
    for (i = 0; i < BUFFER_CACHE_SIZE; i++)
    {
        if (cache->buffers[i] == buffer) goto done;
        if (!cache->buffers[i]) break;
    }

    if (i == BUFFER_CACHE_SIZE)
    {
        i = cache->lru[BUFFER_CACHE_SIZE - 1];
        *evicted = cache->buffers[i];
    }
    cache->buffers[i] = buffer;
    *is_new = 1;

done:
    buffer_cache_touch( cache, i );
    return i;
}

static inline void *buffer_cache_get( const struct buffer_cache *cache, int id )
{
    if (id < 0 || id >= BUFFER_CACHE_SIZE) return NULL;
    return cache->buffers[id];
}

#endif /* __WINE_ANDROID_BUFFER_CACHE_H */
