/*
 * Move an empty segment of a macOS executable below the executable itself.
 *
 * Copyright 2026 Barış Hamil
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

/* The kernel maps the segment before anything else in the process, so it keeps an address range free.
 * The linker only places segments of position-independent executables after __TEXT. dyld wants the load
 * commands in address order, and the chained fixups count segments in load command order. */

#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "windef.h"
#include "tools.h"

#ifdef __APPLE__

#include <mach-o/loader.h>

static const char *file;
static unsigned char *data;
static size_t size;

static void fatal( const char *msg )
{
    fprintf( stderr, "reserve_segment: %s: %s\n", file, msg );
    exit( 1 );
}

static void *get_data( size_t offset, size_t len )
{
    if (offset > size || len > size - offset) fatal( "truncated file" );
    return data + offset;
}

/* move the entry at index 'from' of an array down to index 'to' */
static void rotate( uint32_t *array, uint32_t from, uint32_t to )
{
    uint32_t val = array[from];

    memmove( array + to + 1, array + to, (from - to) * sizeof(*array) );
    array[to] = val;
}

static void move_segment( const char *name, uint64_t addr, uint64_t len )
{
    struct mach_header_64 *header = get_data( 0, sizeof(*header) );
    struct segment_command_64 *seg, *text = NULL, *reserve = NULL;
    struct linkedit_data_command *fixups = NULL;
    struct load_command *cmd;
    uint32_t i, segs = 0, text_idx = 0, reserve_idx = 0, *starts;
    size_t pos = sizeof(*header), start;
    void *copy;

    if (header->magic != MH_MAGIC_64) fatal( "not a 64-bit Mach-O file" );

    for (i = 0; i < header->ncmds; i++, pos += cmd->cmdsize)
    {
        cmd = get_data( pos, sizeof(*cmd) );
        if (cmd->cmdsize < sizeof(*cmd)) fatal( "invalid load command" );
        get_data( pos, cmd->cmdsize );
        if (cmd->cmd == LC_DYLD_CHAINED_FIXUPS) fixups = (struct linkedit_data_command *)cmd;
        if (cmd->cmd != LC_SEGMENT_64) continue;
        seg = (struct segment_command_64 *)cmd;
        if (!strncmp( seg->segname, "__TEXT", sizeof(seg->segname) ))
        {
            text = seg;
            text_idx = segs;
        }
        else if (!strncmp( seg->segname, name, sizeof(seg->segname) ))
        {
            reserve = seg;
            reserve_idx = segs;
        }
        segs++;
    }
    if (!text || !reserve || reserve < text) fatal( "no such segment after __TEXT" );
    if (reserve->filesize) fatal( "the segment is not empty" );
    if (addr + len > text->vmaddr) fatal( "the segment does not fit below __TEXT" );
    if (!fixups) fatal( "no chained fixups" );

    start = fixups->dataoff;
    start += *(uint32_t *)get_data( start + sizeof(int), sizeof(int) );  /* starts_offset */
    starts = get_data( start, (segs + 1) * sizeof(*starts) );
    if (starts[0] != segs) fatal( "unexpected fixups" );
    rotate( starts + 1, reserve_idx, text_idx );

    reserve->vmaddr = addr;
    reserve->vmsize = len;
    if (reserve->nsects)
    {
        struct section_64 *sect = (struct section_64 *)(reserve + 1);

        if (reserve->nsects > 1) fatal( "the segment has more than one section" );
        sect->addr = addr;
        sect->size = len;
    }
    len = reserve->cmdsize;
    copy = xmalloc( len );
    memcpy( copy, reserve, len );
    memmove( (char *)text + len, text, (char *)reserve - (char *)text );
    memcpy( text, copy, len );
    free( copy );
}

int main( int argc, char *argv[] )
{
    FILE *f;

    if (argc != 5)
    {
        fprintf( stderr, "Usage: reserve_segment SEGMENT ADDRESS SIZE FILE\n" );
        return 1;
    }
    file = argv[4];
    if (!(f = fopen( file, "r+b" ))) fatal( "cannot open" );
    fseek( f, 0, SEEK_END );
    size = ftell( f );
    data = xmalloc( size );
    rewind( f );
    if (fread( data, 1, size, f ) != size) fatal( "cannot read" );
    move_segment( argv[1], strtoull( argv[2], NULL, 0 ), strtoull( argv[3], NULL, 0 ));
    rewind( f );
    if (fwrite( data, 1, size, f ) != size || fclose( f )) fatal( "cannot write" );
    return 0;
}

#else  /* __APPLE__ */

int main( int argc, char *argv[] )
{
    fprintf( stderr, "reserve_segment: only supported on macOS\n" );
    return 1;
}

#endif  /* __APPLE__ */
