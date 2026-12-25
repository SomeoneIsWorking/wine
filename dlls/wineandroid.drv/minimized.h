/*
 * Which minimized window comes back once nothing else is shown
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

#ifndef __WINE_ANDROID_MINIMIZED_H
#define __WINE_ANDROID_MINIMIZED_H

/* a smaller window is a program's helper or the taskbar, not something to look at */
#define SHOWN_WINDOW_SIDE 64

struct toplevel_state
{
    unsigned int hwnd;         /* 0 for a free slot */
    int          shown;        /* seen on the desktop, not minimized */
    unsigned int minimized;    /* when it was minimized, counted from 1; 0 when it is not */
};

struct toplevel_list
{
    struct toplevel_state windows[256];
    unsigned int          count;
    unsigned int          serial;
};

static inline struct toplevel_state *find_toplevel( struct toplevel_list *list, unsigned int hwnd, int create )
{
    struct toplevel_state *slot = 0;
    unsigned int i;

    for (i = 0; i < list->count; i++)
    {
        if (list->windows[i].hwnd == hwnd) return &list->windows[i];
        if (!list->windows[i].hwnd && !slot) slot = &list->windows[i];
    }
    if (!create) return 0;
    if (!slot)
    {
        if (list->count == sizeof(list->windows) / sizeof(list->windows[0])) return 0;
        slot = &list->windows[list->count++];
    }
    slot->hwnd = hwnd;
    slot->shown = 0;
    slot->minimized = 0;
    return slot;
}

/* a shown window went: the last minimized one to restore, 0 while another is still shown */
static inline unsigned int toplevel_to_restore( const struct toplevel_list *list )
{
    const struct toplevel_state *last = 0;
    unsigned int i;

    for (i = 0; i < list->count; i++)
    {
        const struct toplevel_state *win = &list->windows[i];
        if (!win->hwnd) continue;
        if (win->shown) return 0;
        if (win->minimized && (!last || win->minimized > last->minimized)) last = win;
    }
    return last ? last->hwnd : 0;
}

/* returns the window to restore, or 0 */
static inline unsigned int toplevel_changed( struct toplevel_list *list, unsigned int hwnd,
                                             int visible, int minimized, int width, int height )
{
    struct toplevel_state *win = find_toplevel( list, hwnd, 1 );
    int was_shown;

    if (!win) return 0;
    was_shown = win->shown;
    win->shown = visible && !minimized && width >= SHOWN_WINDOW_SIDE && height >= SHOWN_WINDOW_SIDE;
    if (!visible || !minimized) win->minimized = 0;
    else if (!win->minimized) win->minimized = ++list->serial;
    /* one that minimizes itself is left so */
    if (!was_shown || win->shown || win->minimized) return 0;
    return toplevel_to_restore( list );
}

static inline unsigned int toplevel_destroyed( struct toplevel_list *list, unsigned int hwnd )
{
    struct toplevel_state *win = find_toplevel( list, hwnd, 0 );
    int was_shown;

    if (!win) return 0;
    was_shown = win->shown;
    win->hwnd = 0;
    return was_shown ? toplevel_to_restore( list ) : 0;
}

#endif /* __WINE_ANDROID_MINIMIZED_H */
