// SPDX-License-Identifier: GPL-3.0-only

#ifndef __HYPR_INPUT_H_INCLUDED__
#define __HYPR_INPUT_H_INCLUDED__

#include <stdbool.h>
#include <stddef.h>

/*
 * Keyboard input through a Hyprland submap instead of a keyboard grab.
 *
 * Taking keyboard focus (even an exclusive layer-shell grab) makes the focused
 * client see a blur, and browsers close their menus, `<select>` dropdowns and
 * extension popups on blur. In this mode the overlay never takes keyboard
 * focus. Instead Hyprland is switched into a submap whose binds swallow the
 * keys and emit `custom>>wl-kbptr:<keysym name>` on the event socket
 * (`.socket2.sock`), which we read here.
 */

#define HYPR_EVENT_PREFIX "custom>>wl-kbptr:"

struct hypr_events {
    int    fd;
    size_t len;
    char   buf[4096];
};

/** Connects to Hyprland's event socket. Returns false if unavailable. */
bool hypr_events_connect(struct hypr_events *ev);

void hypr_events_close(struct hypr_events *ev);

/**
 * Reads what is available and calls `on_key` for each complete wl-kbptr key
 * event, in order. Returns false on EOF/error (Hyprland went away).
 */
bool hypr_events_read(
    struct hypr_events *ev, void (*on_key)(void *data, const char *name),
    void *data
);

/** Switches to the submap `name` ("reset" for the default one). */
bool hypr_set_submap(const char *name);

#endif
