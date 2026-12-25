/*
 * GetOpenFileName and GetSaveFileName asked of the program that started Wine
 *
 * Copyright 2026 SomeoneIsWorking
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

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "wingdi.h"
#include "winuser.h"
#include "commdlg.h"
#include "cderr.h"
#include "shlwapi.h"
#include "cdlg.h"
#include "filedlgbrowser.h"
#include "wine/filerequest.h"

/* the pairs of name and patterns in filter, up to one without patterns */
static UINT add_filters( const WCHAR *filter, UINT max, struct file_request_filter *filters, UINT count )
{
    UINT added;

    for (added = 0; added < max && filter && *filter; added++)
    {
        const WCHAR *spec = filter + wcslen( filter ) + 1;

        if (!*spec) break;
        if (filters)
        {
            filters[count + added].name = filter;
            filters[count + added].spec = spec;
        }
        filter = spec + wcslen( spec ) + 1;
    }
    return added;
}

/* where the dialog starts and the name it proposes, as FILEDLG95_InitControls has it */
static WCHAR *start_folder( const FileOpenDlgInfos *info, const WCHAR **name )
{
    const WCHAR *dir = info->initdir, *file = info->filename, *pos;
    WCHAR *path, *part = NULL;
    DWORD len;

    *name = NULL;
    if (file && *file && !wcspbrk( file, L"*?" ))
    {
        for (*name = pos = file; *pos; pos++)
            if (*pos == '\\' || *pos == '/' || *pos == ':') *name = pos + 1;
        if (*name != file) dir = file;
    }
    if (!dir || !*dir || !(len = GetFullPathNameW( dir, 0, NULL, NULL ))) return NULL;
    if (!(path = malloc( len * sizeof(WCHAR) ))) return NULL;
    GetFullPathNameW( dir, len, path, &part );
    /* a file may stand for its folder */
    if (part && (dir == file || !PathIsDirectoryW( path ))) *part = 0;
    return path;
}

/* a name with a space in it has to be a short one where spaces separate the names */
static WCHAR *without_spaces( const WCHAR *path )
{
    WCHAR *ret = NULL;
    DWORD len;

    if (wcschr( path, ' ' ) && (len = GetShortPathNameW( path, NULL, 0 )) &&
        (ret = malloc( len * sizeof(WCHAR) )))
        GetShortPathNameW( path, ret, len );
    return ret ? ret : wcsdup( path );
}

/* the length of the folder that holds every one of the paths, with its last backslash */
static UINT common_folder( const struct file_request_choice *choice )
{
    const WCHAR *path = choice->paths;
    UINT i, len = PathFindFileNameW( path ) - path;

    for (i = 1; i < choice->path_count; i++)
    {
        path += wcslen( path ) + 1;
        while (len && (wcsnicmp( choice->paths, path, len ) || choice->paths[len - 1] != '\\')) len--;
    }
    return len;
}

/* Several files as the program expects them: the folder, then the names in it, separated by nulls
 * or, without OFN_EXPLORER, by spaces. */
static WCHAR *join_paths( const struct file_request_choice *choice, BOOL explorer, UINT *len, UINT *name )
{
    UINT i, size = 1, folder = common_folder( choice );
    const WCHAR *path = choice->paths;
    WCHAR *ret, *pos, *dir, *file;

    if (!folder) return NULL;  /* on different drives */
    for (i = 0; i < choice->path_count; i++) path += wcslen( path ) + 1;
    size = path - choice->paths + 2 + MAX_PATH;
    if (!(ret = malloc( size * sizeof(WCHAR) ))) return NULL;

    /* a root keeps its backslash */
    lstrcpynW( ret, choice->paths, (folder == 3 ? folder : folder - 1) + 1 );
    if (!explorer && (dir = without_spaces( ret )))
    {
        if (wcslen( dir ) < MAX_PATH) wcscpy( ret, dir );
        free( dir );
    }
    pos = ret + wcslen( ret );
    *name = pos + 1 - ret;

    for (i = 0, path = choice->paths; i < choice->path_count; i++, path += wcslen( path ) + 1)
    {
        *pos++ = explorer ? 0 : ' ';
        if (!explorer && (file = without_spaces( path )))
        {
            const WCHAR *short_name = PathFindFileNameW( file );
            if (wcschr( path + folder, '\\' ) || wcslen( short_name ) > wcslen( path + folder ))
                short_name = path + folder;
            wcscpy( pos, short_name );
            free( file );
        }
        else wcscpy( pos, path + folder );
        pos += wcslen( pos );
    }
    *pos++ = 0;
    if (explorer) *pos++ = 0;
    *len = pos - ret;
    return ret;
}

/* the length of str in the program's characters */
static UINT text_length( const FileOpenDlgInfos *info, const WCHAR *str, UINT len )
{
    return info->unicode || !len ? len : WideCharToMultiByte( CP_ACP, 0, str, len, NULL, 0, NULL, NULL );
}

static void store_text( const FileOpenDlgInfos *info, const WCHAR *str, UINT len, WCHAR *buffer, UINT size )
{
    if (info->unicode) memcpy( buffer, str, min( len, size ) * sizeof(WCHAR) );
    else WideCharToMultiByte( CP_ACP, 0, str, len, (char *)buffer, size, NULL, NULL );
}

/* the pattern the dialog was left on goes behind the custom filter's name */
static void store_custom_filter( const FileOpenDlgInfos *info, const WCHAR *spec )
{
    OPENFILENAMEW *ofn = info->ofnInfos;
    UINT name, len = wcslen( spec ) + 1;

    if (!ofn->lpstrCustomFilter) return;
    name = 1 + (info->unicode ? wcslen( ofn->lpstrCustomFilter ) : strlen( (char *)ofn->lpstrCustomFilter ));
    if (name + text_length( info, spec, len ) > ofn->nMaxCustFilter) return;
    if (info->unicode) store_text( info, spec, len, ofn->lpstrCustomFilter + name, ofn->nMaxCustFilter - name );
    else store_text( info, spec, len, (WCHAR *)((char *)ofn->lpstrCustomFilter + name), ofn->nMaxCustFilter - name );
}

static BOOL store_choice( const FileOpenDlgInfos *info, const struct file_request_choice *choice )
{
    OPENFILENAMEW *ofn = info->ofnInfos;
    BOOL several = ofn->Flags & OFN_ALLOWMULTISELECT;
    const WCHAR *file = PathFindFileNameW( choice->paths ), *ext = PathFindExtensionW( choice->paths );
    WCHAR *text, *folder;
    UINT len, size, name;

    if (choice->path_count > 1)
    {
        if (!(text = join_paths( choice, ofn->Flags & OFN_EXPLORER, &len, &name )))
        {
            COMDLG32_SetCommDlgExtendedError( FNERR_INVALIDFILENAME );
            return FALSE;
        }
    }
    else
    {
        len = wcslen( choice->paths ) + 1;
        if (!(text = calloc( len + 1, sizeof(WCHAR) ))) return FALSE;
        wcscpy( text, choice->paths );
        if (several) len++;
        name = file - choice->paths;
    }

    size = text_length( info, text, len );
    if (size > ofn->nMaxFile)
    {
        /* the size it takes goes in the first two bytes */
        if (ofn->lpstrFile && ofn->nMaxFile * (info->unicode ? sizeof(WCHAR) : 1) >= sizeof(WORD))
            *(WORD *)ofn->lpstrFile = min( size, 0xffff );
        COMDLG32_SetCommDlgExtendedError( FNERR_BUFFERTOOSMALL );
        free( text );
        return FALSE;
    }
    if (ofn->lpstrFile) store_text( info, text, len, ofn->lpstrFile, ofn->nMaxFile );
    ofn->nFileOffset = text_length( info, text, name );
    ofn->nFileExtension = 0;
    free( text );

    if (choice->path_count == 1)
    {
        if (*ext) ofn->nFileExtension = text_length( info, choice->paths, ext - choice->paths ) + 1;
        if (ofn->lpstrFileTitle && ofn->nMaxFileTitle)
        {
            WCHAR *title = ofn->lpstrFileTitle;

            store_text( info, file, wcslen( file ) + 1, title, ofn->nMaxFileTitle );
            if (info->unicode) title[ofn->nMaxFileTitle - 1] = 0;
            else ((char *)title)[ofn->nMaxFileTitle - 1] = 0;
        }
        if (info->defext)
        {
            if (*ext && !wcsicmp( ext + 1, info->defext )) ofn->Flags &= ~OFN_EXTENSIONDIFFERENT;
            else ofn->Flags |= OFN_EXTENSIONDIFFERENT;
        }
    }

    if (!(ofn->Flags & OFN_NOCHANGEDIR) && (folder = wcsdup( choice->paths )))
    {
        folder[file - choice->paths] = 0;
        SetCurrentDirectoryW( folder );
        free( folder );
    }
    return TRUE;
}

/***********************************************************************
 *           request_file_name
 *
 * Returns FALSE when a dialog has to be shown; else ret is what the program is told.
 */
BOOL request_file_name( FileOpenDlgInfos *info, UINT type, BOOL *ret )
{
    OPENFILENAMEW *ofn = info->ofnInfos;
    struct file_request request = { 0 };
    struct file_request_choice choice;
    struct file_request_filter *filters = NULL;
    enum file_request_result result;
    UINT custom, count;
    WCHAR *folder;

    /* what the program adds to the dialog can only be shown there */
    if (ofn->Flags & (OFN_ENABLETEMPLATE | OFN_ENABLETEMPLATEHANDLE)) return FALSE;

    custom = add_filters( info->customfilter, 1, NULL, 0 );
    count = custom + add_filters( info->filter, UINT_MAX, NULL, 0 );
    if (count)
    {
        if (!(filters = malloc( count * sizeof(*filters) ))) return FALSE;
        add_filters( info->customfilter, custom, filters, 0 );
        add_filters( info->filter, count - custom, filters, custom );
        /* 0 is the custom filter */
        request.filter = ofn->nFilterIndex + custom;
        if (request.filter) request.filter--;
        if (request.filter >= count) request.filter = 0;
    }

    folder = start_folder( info, &request.name );
    request.kind = type == SAVE_DIALOG ? FILE_REQUEST_SAVE : FILE_REQUEST_OPEN;
    request.title = info->title;
    request.folder = folder;
    request.extension = info->defext;
    request.filters = filters;
    request.filter_count = count;
    if (info->defext) request.flags |= FILE_REQUEST_FILTER_EXT;
    if (type == SAVE_DIALOG)
    {
        if (ofn->Flags & OFN_OVERWRITEPROMPT) request.flags |= FILE_REQUEST_ASK_REPLACE;
    }
    else
    {
        if (ofn->Flags & OFN_ALLOWMULTISELECT) request.flags |= FILE_REQUEST_SEVERAL;
        if (ofn->Flags & OFN_FILEMUSTEXIST) request.flags |= FILE_REQUEST_MUST_EXIST;
        else if (ofn->Flags & OFN_CREATEPROMPT) request.flags |= FILE_REQUEST_ASK_CREATE;
    }

    result = __wine_ask_for_files( ofn->hwndOwner, &request, &choice );
    if (result == FILE_REQUEST_CHOSEN)
    {
        if (count)
        {
            ofn->nFilterIndex = choice.filter + 1 - custom;
            if (choice.filter >= custom) store_custom_filter( info, filters[choice.filter].spec );
        }
        /* its check box is not there to be set */
        if (ofn->Flags & OFN_HIDEREADONLY || type == SAVE_DIALOG) ofn->Flags &= ~OFN_READONLY;
        *ret = store_choice( info, &choice );
        HeapFree( GetProcessHeap(), 0, choice.paths );
    }
    else *ret = FALSE;

    free( folder );
    free( filters );
    return result != FILE_REQUEST_UNANSWERED;
}
