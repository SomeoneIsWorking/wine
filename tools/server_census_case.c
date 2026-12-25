/*
 * A program whose requests to the Wine server are known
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

/* "server_census.py prove" runs this with 0 and with 1000 and expects the second to have made exactly the requests
 * listed there more than the first. Every run starts two children, which end at once. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static void start_child( const char *self )
{
    char line[MAX_PATH + 16];
    STARTUPINFOA startup = { sizeof(startup) };
    PROCESS_INFORMATION process;

    snprintf( line, sizeof(line), "\"%s\" child", self );
    if (!CreateProcessA( NULL, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process )) exit( 2 );
    WaitForSingleObject( process.hProcess, INFINITE );
    CloseHandle( process.hThread );
    CloseHandle( process.hProcess );
}

int main( int argc, char **argv )
{
    int i, rounds = argc > 1 ? atoi( argv[1] ) : 0;
    LARGE_INTEGER frequency, begin, end;
    char value[256];
    DWORD size;
    HKEY key, keys[1000];
    MSG msg;

    if (argc > 1 && !strcmp( argv[1], "child" )) return 0;
    if (rounds > 1000) return 1;
    start_child( argv[0] );
    start_child( argv[0] );
    PeekMessageA( &msg, NULL, 0, 0, PM_NOREMOVE );
    if (RegOpenKeyExA( HKEY_LOCAL_MACHINE, "Software", 0, KEY_READ, &key )) return 3;

    for (i = 0; i < rounds; i++)
    {
        CloseHandle( CreateEventA( NULL, TRUE, FALSE, NULL ) );
        CloseHandle( CreateMutexA( NULL, FALSE, NULL ) );
        size = sizeof(value);
        RegQueryValueExA( key, "no such value", NULL, NULL, (BYTE *)value, &size );
        PostThreadMessageA( GetCurrentThreadId(), WM_USER, i, 0 );
    }

    /* nothing but requests between the two times */
    QueryPerformanceFrequency( &frequency );
    QueryPerformanceCounter( &begin );
    for (i = 0; i < rounds; i++) RegOpenKeyExA( key, "Microsoft", 0, KEY_READ, &keys[i] );
    QueryPerformanceCounter( &end );
    for (i = 0; i < rounds; i++) RegCloseKey( keys[i] );

    printf( "open_key took %lld us\n", (end.QuadPart - begin.QuadPart) * 1000000 / frequency.QuadPart );
    return 0;
}
