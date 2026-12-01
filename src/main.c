// SPDX-License-Identifier: GPL-3.0-only

#include "config.h"
#include "fractional-scale-v1-client-protocol.h"
#include "log.h"
#include "mode.h"
#include "state.h"
#include "surface_buffer.h"
#include "utils_wayland.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#include <cairo/cairo.h>
#include <dirent.h>
#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include <wayland-client-protocol.h>
#include <wayland-client.h>
#include <wayland-util.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

// Set from a signal handler so the main loop can wind down cleanly. This is
// not just tidiness now that a drag can be in flight: a held button is only
// ever released by us, so exiting without doing it leaves the whole session
// with a stuck mouse button. `SIGTERM` in particular is routine -- it is how a
// newly launched instance replaces this one.
static volatile sig_atomic_t interrupted     = 0;
static int                   signal_pipe[2]  = {-1, -1};

static void handle_interrupt(int signal) {
    interrupted = 1;

    // Wake the main loop. A flag on its own is not enough: libwayland's
    // `wl_display_poll()` retries on `EINTR`, so a signal never breaks
    // `wl_display_dispatch()` out of its poll and the flag would not be looked
    // at again until some unrelated event arrived. With a button held down
    // that is the difference between releasing it and leaving the session with
    // a stuck mouse button.
    if (signal_pipe[1] != -1) {
        const uint8_t byte = 1;
        ssize_t       ignored = write(signal_pipe[1], &byte, 1);
        (void)ignored;
    }
}

static void install_signal_handlers(void) {
    if (pipe(signal_pipe) != 0) {
        LOG_ERR("Could not create the signal pipe.");
        signal_pipe[0] = signal_pipe[1] = -1;
    }

    struct sigaction sa = {.sa_handler = handle_interrupt};
    sigemptyset(&sa.sa_mask);

    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

/**
 * Dispatch Wayland events until we are done or a signal arrives.
 *
 * This is `wl_display_dispatch()` split open so the poll can watch the signal
 * pipe alongside the display fd -- see `handle_interrupt()` for why waiting
 * inside libwayland's own poll is not good enough.
 */
static void handle_hypr_key(void *data, const char *name);

static void run_event_loop(struct state *state) {
    struct wl_display *display = state->wl_display;

    while (state->running && !interrupted) {
        while (wl_display_prepare_read(display) != 0) {
            if (wl_display_dispatch_pending(display) == -1) {
                return;
            }
        }

        if (wl_display_flush(display) == -1 && errno != EAGAIN) {
            wl_display_cancel_read(display);
            return;
        }

        // A negative fd is ignored by poll(), so unused slots are harmless.
        struct pollfd fds[] = {
            {.fd = wl_display_get_fd(display), .events = POLLIN},
            {.fd = signal_pipe[0],             .events = POLLIN},
            {.fd = state->hypr_events.fd,      .events = POLLIN},
        };

        if (poll(fds, 3, -1) == -1) {
            wl_display_cancel_read(display);
            if (errno == EINTR) {
                continue;
            }
            return;
        }

        if (fds[1].revents != 0) {
            wl_display_cancel_read(display);
            return;
        }

        if (fds[2].revents != 0) {
            // Handled outside the prepared read: key handling sends requests
            // and may roundtrip (scroll), which must not happen mid-read.
            wl_display_cancel_read(display);
            if (!hypr_events_read(
                    &state->hypr_events, handle_hypr_key, state
                )) {
                LOG_ERR("Lost the Hyprland event socket.");
                return;
            }
            continue;
        }

        if (!(fds[0].revents & POLLIN)) {
            wl_display_cancel_read(display);
            continue;
        }

        if (wl_display_read_events(display) == -1 ||
            wl_display_dispatch_pending(display) == -1) {
            return;
        }
    }
}

// Ensure only a single wl-kbptr instance drives the pointer at a time. If
// another instance is already running, terminate it so a new launch replaces
// the old overlay instead of stacking a second one on top of it. This is also
// the recovery path if an instance ever gets stuck: launching wl-kbptr again
// dismisses it.
static void terminate_other_instances(void) {
    pid_t killed[64];
    int   n_killed = 0;

    DIR *proc = opendir("/proc");
    if (proc == NULL) {
        return;
    }

    const pid_t self = getpid();
    struct dirent *ent;
    while ((ent = readdir(proc)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
            continue;
        }

        pid_t pid = (pid_t)atoi(ent->d_name);
        if (pid <= 0 || pid == self) {
            continue;
        }

        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        FILE *f = fopen(path, "r");
        if (f == NULL) {
            continue;
        }

        // `comm` holds the bare, newline-terminated executable name. Match it
        // exactly so we spare the `wl-kbptr-*-active-win` helper scripts.
        char name[64];
        bool is_us = fgets(name, sizeof(name), f) != NULL &&
                     (name[strcspn(name, "\n")] = '\0',
                      strcmp(name, "wl-kbptr") == 0);
        fclose(f);

        if (is_us && kill(pid, SIGTERM) == 0 &&
            n_killed < (int)(sizeof(killed) / sizeof(killed[0]))) {
            killed[n_killed++] = pid;
        }
    }
    closedir(proc);

    // Wait (up to ~500ms each) for them to actually exit before we bring up
    // our own layer surface, so the compositor is not tearing down the old
    // overlay while it maps ours.
    for (int i = 0; i < n_killed; i++) {
        for (int t = 0; t < 50 && kill(killed[i], 0) == 0; t++) {
            usleep(10000);
        }
    }
}

static void send_frame(struct state *state) {
    int32_t scale_120 = state->fractional_scale;
    if (scale_120 == 0) {
        // Falling back to the output scale if fractional scale is not received.
        scale_120 =
            (state->current_output == NULL ? 1 : state->current_output->scale) *
            120;
    }

    struct surface_buffer *surface_buffer = get_next_buffer(
        state->wl_shm, &state->surface_buffer_pool,
        state->surface_width * scale_120 / 120,
        state->surface_height * scale_120 / 120
    );
    if (surface_buffer == NULL) {
        return;
    }
    surface_buffer->state = SURFACE_BUFFER_BUSY;

    cairo_t *cairo = surface_buffer->cairo;
    cairo_identity_matrix(cairo);
    cairo_scale(cairo, scale_120 / 120.0, scale_120 / 120.0);
    mode_render(state, cairo);

    wl_surface_set_buffer_scale(state->wl_surface, 1);

    wl_surface_attach(state->wl_surface, surface_buffer->wl_buffer, 0, 0);
    wp_viewport_set_destination(
        state->wp_viewport, state->surface_width, state->surface_height
    );
    wl_surface_damage(
        state->wl_surface, 0, 0, state->surface_width, state->surface_height
    );
    wl_surface_commit(state->wl_surface);
}

/**
 * Send a 1x1px transparent surface.
 *
 * This is used so that the surface is shown on the screen which triggers the
 * `surface.enter()` event callback.
 */
static void send_transparent_frame(struct state *state) {
    struct surface_buffer *surface_buffer =
        get_next_buffer(state->wl_shm, &state->surface_buffer_pool, 1, 1);
    if (surface_buffer == NULL) {
        return;
    }
    surface_buffer->state = SURFACE_BUFFER_BUSY;
    cairo_t *cairo        = surface_buffer->cairo;
    cairo_set_operator(cairo, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cairo, 0, 0, 0, 0);
    cairo_fill(cairo);
    wl_surface_attach(state->wl_surface, surface_buffer->wl_buffer, 0, 0);
    wp_viewport_set_destination(
        state->wp_viewport, state->surface_width, state->surface_height
    );
    wl_surface_damage(state->wl_surface, 0, 0, 1, 1);
    wl_surface_commit(state->wl_surface);
}

static void surface_callback_done(
    void *data, struct wl_callback *callback, uint32_t callback_data
) {
    struct state *state = data;
    send_frame(state);

    wl_callback_destroy(state->wl_surface_callback);
    state->wl_surface_callback = NULL;
}

const struct wl_callback_listener surface_callback_listener = {
    .done = surface_callback_done,
};

static void request_frame(struct state *state) {
    if (state->wl_surface_callback != NULL) {
        return;
    }

    state->wl_surface_callback = wl_surface_frame(state->wl_surface);
    wl_callback_add_listener(
        state->wl_surface_callback, &surface_callback_listener, state
    );
    wl_surface_commit(state->wl_surface);
}

bool compute_initial_area(struct state *state, struct rect *initial_area) {
    if (initial_area->w == -1) {
        initial_area->x = 0;
        initial_area->y = 0;
        initial_area->w = state->surface_width;
        initial_area->h = state->surface_height;
    } else {
        if (initial_area->x < 0) {
            initial_area->w += initial_area->x;
            initial_area->x  = 0;
        }

        if (initial_area->y < 0) {
            initial_area->h += initial_area->y;
            initial_area->y  = 0;
        }

        if (initial_area->w + initial_area->x > state->current_output->width) {
            initial_area->w = state->current_output->width - initial_area->x;
        }

        if (initial_area->h + initial_area->y > state->current_output->height) {
            initial_area->h = state->current_output->height - initial_area->y;
        }
    }

    if (initial_area->w <= 0 || initial_area->h <= 0) {
        LOG_ERR(
            "Initial area (%dx%d) is too small.", initial_area->w,
            initial_area->h
        );
        return false;
    }

    return true;
}

static void noop() {}

static void load_home_row(
    struct xkb_keymap *keymap, char **home_row, char *home_row_buffer
) {
    static const xkb_keycode_t key_codes[] = {
        // Selection keys (25), laid out as a contiguous 5x5 grid that mirrors
        // the keyboard: each screen row is a contiguous run of 5 keyboard
        // keys, with each keyboard row wrapped across two screen rows (left
        // half / right half). The bottom-right keys (n m , . /) are left out.
        //   q w e r t
        //   y u i o p
        //   a s d f g
        //   h j k l ;
        //   z x c v b
        0x18, // q
        0x19, // w
        0x1a, // e
        0x1b, // r
        0x1c, // t
        0x1d, // y
        0x1e, // u
        0x1f, // i
        0x20, // o
        0x21, // p
        0x26, // a
        0x27, // s
        0x28, // d
        0x29, // f
        0x2a, // g
        0x2b, // h
        0x2c, // j
        0x2d, // k
        0x2e, // l
        0x2f, // ;
        0x34, // z
        0x35, // x
        0x36, // c
        0x37, // v
        0x38, // b
        // Click keys (3) - the otherwise-unused bottom-right keys.
        0x39, // n (left)
        0x3a, // m (right)
        0x3b, // , (middle)
    };

    _Static_assert(
        sizeof(key_codes) / sizeof(key_codes[0]) == HOME_ROW_LEN_WITH_BTN,
        "key_codes must provide exactly HOME_ROW_LEN_WITH_BTN keys"
    );

    struct xkb_state *xkb_state = xkb_state_new(keymap);

    // Build into scratch space first. A seat's keymap can change while we run
    // (any virtual-keyboard client, e.g. wtype or an on-screen keyboard, swaps
    // it for its own minimal one), and such a keymap will not map every key we
    // need. In that case keep the mapping we already have rather than tearing
    // the process down.
    char   scratch[HOME_ROW_BUFFER_LEN];
    size_t offsets[HOME_ROW_LEN_WITH_BTN];
    char  *buffer      = scratch;
    size_t buffer_size = HOME_ROW_BUFFER_LEN;

    for (int i = 0; i < sizeof(key_codes) / sizeof(key_codes[0]); i++) {
        xkb_keysym_t keysym =
            xkb_state_key_get_one_sym(xkb_state, key_codes[i]);
        int char_len = xkb_keysym_to_utf8(keysym, buffer, buffer_size);

        if (char_len <= 0) {
            LOG_WARN(
                "Keycode 0x%x has no UTF-8 representation in the given "
                "keymap; keeping the previous home row keys.",
                key_codes[i]
            );
            xkb_state_unref(xkb_state);
            return;
        }

        offsets[i]   = buffer - scratch;
        buffer      += char_len;
        buffer_size -= char_len;
    }

    memcpy(home_row_buffer, scratch, buffer - scratch);
    for (int i = 0; i < HOME_ROW_LEN_WITH_BTN; i++) {
        home_row[i] = home_row_buffer + offsets[i];
    }

    xkb_state_unref(xkb_state);
}

static void handle_keyboard_keymap(
    void *data, struct wl_keyboard *keyboard, uint32_t format, int fd,
    uint32_t size
) {
    struct seat *seat = data;
    if (seat->xkb_state != NULL) {
        xkb_state_unref(seat->xkb_state);
        seat->xkb_state = NULL;
    }
    if (seat->xkb_keymap != NULL) {
        xkb_keymap_unref(seat->xkb_keymap);
        seat->xkb_keymap = NULL;
    }

    switch (format) {
    case WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP:
        seat->xkb_keymap = xkb_keymap_new_from_names(
            seat->xkb_context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS
        );
        break;

    case WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1:;
        void *buffer = mmap(NULL, size - 1, PROT_READ, MAP_PRIVATE, fd, 0);
        if (buffer == MAP_FAILED) {
            LOG_ERR("Could not mmap keymap data.");
            return;
        }

        seat->xkb_keymap = xkb_keymap_new_from_buffer(
            seat->xkb_context, buffer, size - 1, XKB_KEYMAP_FORMAT_TEXT_V1,
            XKB_KEYMAP_COMPILE_NO_FLAGS
        );

        munmap(buffer, size - 1);
        close(fd);
        break;
    }

    if (seat->state->config.general.home_row_keys == NULL) {
        load_home_row(
            seat->xkb_keymap, seat->state->home_row,
            seat->state->home_row_buffer
        );
    }
    seat->xkb_state = xkb_state_new(seat->xkb_keymap);
}

static void
handle_key_press(struct state *state, xkb_keysym_t key_sym, char *text) {
    if (!state->running) {
        return;
    }

    // Escape always quits, even before a mode has been entered. Without this
    // a failure to enter a mode would leave the overlay undismissable.
    if (key_sym == XKB_KEY_Escape) {
        state->running = false;
        return;
    }

    bool redraw = mode_handle_key(state, key_sym, text);
    if (has_last_mode_returned(state)) {
        state->running = false;
    } else if (redraw) {
        request_frame(state);
    }
}

static void handle_keyboard_key(
    void *data, struct wl_keyboard *keyboard, uint32_t serial, uint32_t time,
    uint32_t key, uint32_t key_state
) {
    struct seat        *seat = data;
    char                text[64];
    const xkb_keycode_t key_code = key + 8;
    const xkb_keysym_t  key_sym =
        xkb_state_key_get_one_sym(seat->xkb_state, key_code);
    xkb_keysym_to_utf8(key_sym, text, sizeof(text));

    if (key_state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        handle_key_press(seat->state, key_sym, text);
    }
}

// A key arriving from the Hyprland submap, named by its keysym (e.g. `j`,
// `ntilde`, `Return`). Hyprland already resolved it through the user's layout,
// so it matches the home row loaded from the same keymap.
static void handle_hypr_key(void *data, const char *name) {
    struct state *state   = data;
    xkb_keysym_t  key_sym = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
    if (key_sym == XKB_KEY_NoSymbol) {
        key_sym = xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
    }
    if (key_sym == XKB_KEY_NoSymbol) {
        LOG_WARN("Unknown key '%s' from Hyprland.", name);
        return;
    }

    char text[64];
    xkb_keysym_to_utf8(key_sym, text, sizeof(text));
    handle_key_press(state, key_sym, text);
}

static void handle_keyboard_modifiers(
    void *data, struct wl_keyboard *keyboard, uint32_t serial,
    uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked,
    uint32_t group
) {
    struct seat *seat = data;
    xkb_state_update_mask(
        seat->xkb_state, mods_depressed, mods_latched, mods_locked, 0, 0, group
    );
}

static const struct wl_keyboard_listener wl_keyboard_listener = {
    .keymap      = handle_keyboard_keymap,
    .enter       = noop,
    .leave       = noop,
    .key         = handle_keyboard_key,
    .modifiers   = handle_keyboard_modifiers,
    .repeat_info = noop,
};

static void handle_seat_capabilities(
    void *data, struct wl_seat *wl_seat, uint32_t capabilities
) {
    struct seat *seat = data;
    if (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) {
        seat->wl_keyboard = wl_seat_get_keyboard(seat->wl_seat);
        wl_keyboard_add_listener(
            seat->wl_keyboard, &wl_keyboard_listener, data
        );
    }
}

const struct wl_seat_listener wl_seat_listener = {
    .name         = noop,
    .capabilities = handle_seat_capabilities,
};

static void free_seats(struct wl_list *seats) {
    struct seat *seat;
    struct seat *tmp;
    wl_list_for_each_safe (seat, tmp, seats, link) {
        if (seat->wl_keyboard != NULL) {
            wl_keyboard_destroy(seat->wl_keyboard);
        }

        if (seat->xkb_state != NULL) {
            xkb_state_unref(seat->xkb_state);
        }
        if (seat->xkb_keymap != NULL) {
            xkb_keymap_unref(seat->xkb_keymap);
        }
        xkb_context_unref(seat->xkb_context);

        wl_seat_destroy(seat->wl_seat);
        wl_list_remove(&seat->link);
        free(seat);
    }
}

static void free_outputs(struct wl_list *outputs) {
    struct output *output;
    struct output *tmp;
    wl_list_for_each_safe (output, tmp, outputs, link) {
        wl_output_destroy(output->wl_output);
        zxdg_output_v1_destroy(output->xdg_output);
        wl_list_remove(&output->link);
        free(output->name);
        free(output);
    }
}

static struct output *find_output_from_wl_output(
    struct wl_list *outputs, struct wl_output *wl_output
) {
    struct output *output;
    wl_list_for_each (output, outputs, link) {
        if (wl_output == output->wl_output) {
            return output;
        }
    }

    return NULL;
}

static void
handle_output_scale(void *data, struct wl_output *wl_output, int32_t scale) {
    struct output *output = data;
    output->scale         = scale;
}

static void handle_output_geometry(
    void *data, struct wl_output *wl_output, int32_t x, int32_t y,
    int32_t physical_width, int32_t physical_height, int32_t subpixel,
    const char *make, const char *model, int32_t transform
) {
    struct output *output = data;
    output->transform     = transform;
}

const static struct wl_output_listener output_listener = {
    .name        = noop,
    .geometry    = handle_output_geometry,
    .mode        = noop,
    .scale       = handle_output_scale,
    .description = noop,
    .done        = noop,
};

static void handle_xdg_output_logical_position(
    void *data, struct zxdg_output_v1 *xdg_output, int32_t x, int32_t y
) {
    struct output *output = data;
    output->x             = x;
    output->y             = y;
}

static void handle_xdg_output_logical_size(
    void *data, struct zxdg_output_v1 *xdg_output, int32_t w, int32_t h
) {
    struct output *output = data;
    output->width         = w;
    output->height        = h;
}

static void handle_xdg_output_name(
    void *data, struct zxdg_output_v1 *xdg_output, const char *name
) {
    struct output *output = data;
    output->name          = strdup(name);
}

const static struct zxdg_output_v1_listener xdg_output_listener = {
    .logical_position = handle_xdg_output_logical_position,
    .logical_size     = handle_xdg_output_logical_size,
    .done             = noop,
    .name             = handle_xdg_output_name,
    .description      = noop,
};

static void load_xdg_outputs(struct state *state) {
    struct output *output;
    wl_list_for_each (output, &state->outputs, link) {
        output->xdg_output = zxdg_output_manager_v1_get_xdg_output(
            state->xdg_output_manager, output->wl_output
        );
        zxdg_output_v1_add_listener(
            output->xdg_output, &xdg_output_listener, output
        );
    }

    wl_display_roundtrip(state->wl_display);
}

static void enter_first_mode(struct state *state) {
    if (state->current_mode == NO_MODE_ENTERED) {
        if (!compute_initial_area(state, &state->initial_area)) {
            state->running = false;
            return;
        }

        LOG_DEBUG(
            "Initial area: %dx%d+%d+%d", state->initial_area.w,
            state->initial_area.h, state->initial_area.x, state->initial_area.y
        );

        LOG_DEBUG(
            "Output: %s (position: %dx%d+%d+%d, transform: %d)",
            state->current_output->name, state->current_output->width,
            state->current_output->height, state->current_output->x,
            state->current_output->y, state->current_output->transform
        );

        enter_next_mode(state, state->initial_area);

        if (state->running) {
            send_frame(state);
        }
    }
}

static void handle_surface_enter(
    void *data, struct wl_surface *surface, struct wl_output *wl_output
) {
    struct state  *state = data;
    struct output *output =
        find_output_from_wl_output(&state->outputs, wl_output);
    state->current_output = output;

    if (state->surface_configured) {
        enter_first_mode(state);
    }
}

static const struct wl_surface_listener surface_listener = {
    .enter                      = handle_surface_enter,
    .leave                      = noop,
    .preferred_buffer_transform = noop,
    .preferred_buffer_scale     = noop,
};

static void handle_registry_global(
    void *data, struct wl_registry *registry, uint32_t name,
    const char *interface, uint32_t version
) {
    struct state *state = data;

    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        state->wl_compositor =
            wl_registry_bind(registry, name, &wl_compositor_interface, 4);

    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        state->wl_shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);

    } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0) {
        state->wl_layer_shell =
            wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, 2);

    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        struct seat *seat = calloc(1, sizeof(struct seat));
        seat->wl_seat = wl_registry_bind(registry, name, &wl_seat_interface, 7);
        seat->wl_keyboard = NULL;
        seat->xkb_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        seat->xkb_state   = NULL;
        seat->xkb_keymap  = NULL;
        seat->state       = state;

        wl_seat_add_listener(seat->wl_seat, &wl_seat_listener, seat);
        wl_list_insert(&state->seats, &seat->link);

    } else if (strcmp(interface, wl_output_interface.name) == 0) {
        struct wl_output *wl_output =
            wl_registry_bind(registry, name, &wl_output_interface, 3);
        struct output *output = calloc(1, sizeof(struct output));
        output->wl_output     = wl_output;
        output->scale         = 1;

        wl_output_add_listener(output->wl_output, &output_listener, output);
        wl_list_insert(&state->outputs, &output->link);

    } else if (strcmp(interface, zxdg_output_manager_v1_interface.name) == 0) {
        state->xdg_output_manager = wl_registry_bind(
            registry, name, &zxdg_output_manager_v1_interface, 2
        );

    } else if (strcmp(
                   interface, zwlr_virtual_pointer_manager_v1_interface.name
               ) == 0) {
        state->wl_virtual_pointer_mgr = wl_registry_bind(
            registry, name, &zwlr_virtual_pointer_manager_v1_interface, 2
        );
    } else if (strcmp(interface, wp_viewporter_interface.name) == 0) {
        state->wp_viewporter =
            wl_registry_bind(registry, name, &wp_viewporter_interface, 1);
    } else if (strcmp(
                   interface, wp_fractional_scale_manager_v1_interface.name
               ) == 0) {
        state->fractional_scale_mgr = wl_registry_bind(
            registry, name, &wp_fractional_scale_manager_v1_interface, 1
        );
#if OPENCV_ENABLED
    } else if (strcmp(interface, zwlr_screencopy_manager_v1_interface.name) ==
               0) {
        state->wl_screencopy_manager = wl_registry_bind(
            registry, name, &zwlr_screencopy_manager_v1_interface, 1
        );
#endif
    }
}

const struct wl_registry_listener wl_registry_listener = {
    .global        = handle_registry_global,
    .global_remove = noop,
};

static void handle_layer_surface_configure(
    void *data, struct zwlr_layer_surface_v1 *layer_surface, uint32_t serial,
    uint32_t width, uint32_t height
) {
    struct state *state   = data;
    state->surface_width  = width;
    state->surface_height = height;
    zwlr_layer_surface_v1_ack_configure(layer_surface, serial);

    if (state->current_output != NULL) {
        enter_first_mode(state);
    } else if (!state->surface_configured) {
        send_transparent_frame(state);
    }

    state->surface_configured = true;
}

static void handle_layer_surface_closed(
    void *data, struct zwlr_layer_surface_v1 *layer_surface
) {
    struct state *state = data;
    state->running      = false;
}

const struct zwlr_layer_surface_v1_listener wl_layer_surface_listener = {
    .configure = handle_layer_surface_configure,
    .closed    = handle_layer_surface_closed,
};

static void fractional_scale_preferred(
    void *data, struct wp_fractional_scale_v1 *fractional_scale, uint32_t scale
) {
    struct state *state     = data;
    int32_t       old_scale = state->fractional_scale;
    state->fractional_scale = scale;

    if (old_scale != 0 && old_scale != scale) {
        request_frame(state);
    }
}

const struct wp_fractional_scale_v1_listener fractional_scale_listener = {
    .preferred_scale = fractional_scale_preferred,
};

static struct output *
find_output_from_rect(struct state *state, struct rect *rect) {
    struct output *output;
    wl_list_for_each (output, &state->outputs, link) {
        if (output->x <= rect->x && output->y <= rect->y &&
            output->x + output->width > rect->x &&
            output->y + output->height > rect->y) {
            return output;
        }
    }

    return NULL;
}

static struct output *find_output_by_name(struct state *state, char *name) {
    struct output *output;
    wl_list_for_each (output, &state->outputs, link) {
        if (strcmp(output->name, name) == 0) {
            return output;
        }
    }

    return NULL;
}

static void print_result(struct state *state) {
    char click = 'n';
    switch (state->click) {
    case CLICK_LEFT_BTN:
        click = 'l';
        break;
    case CLICK_MIDDLE_BTN:
        click = 'm';
        break;
    case CLICK_RIGHT_BTN:
        click = 'r';
        break;
    case CLICK_DRAG:
        click = 'd';
        break;
    case CLICK_NONE:
        click = 'n';
    }

    // The area is where the button is released. A drag adds where it was
    // pressed as a trailing field; every other run prints exactly what it
    // always has.
    if (state->click == CLICK_DRAG) {
        printf(
            "%dx%d+%d+%d +%d+%d %c +%d+%d\n", state->result.w, state->result.h,
            state->result.x, state->result.y, state->current_output->x,
            state->current_output->y, click, state->drag.start_x,
            state->drag.start_y
        );
        return;
    }

    printf(
        "%dx%d+%d+%d +%d+%d %c\n", state->result.w, state->result.h,
        state->result.x, state->result.y, state->current_output->x,
        state->current_output->y, click
    );
}

static void print_usage() {
    puts("wl-kbptr [OPTION...]\n");

    puts(" -h, --help          show this help");
    puts(" --help-config       show help on configuration");
    puts(" -v, --version       show version");
    puts(" -c, --config=FILE   use given configuration file");
    puts(" -r, --restrict=AREA restrict to given area (wxh+x+y)");
    puts(" -o, --option        set configuration option");
    puts(" -O, --output        specify display output to use");
    puts(" -p, --only-print    only print, don't move the cursor or click");
    puts(" -d, --drag          hold the button down between two selections");
}

static void print_version() {
    printf("wl-kbptr %s", VERSION);
#if OPENCV_ENABLED
    printf(" (opencv)");
#endif
    puts("");
}

int main(int argc, char **argv) {
    struct state state = {
        .wl_display          = NULL,
        .wl_registry         = NULL,
        .wl_compositor       = NULL,
        .wl_shm              = NULL,
        .wl_layer_shell      = NULL,
        .wl_surface          = NULL,
        .wl_surface_callback = NULL,
        .wl_layer_surface    = NULL,
        .surface_configured  = false,
#if OPENCV_ENABLED
        .wl_screencopy_manager = NULL,
#endif
        .wp_viewporter        = NULL,
        .fractional_scale_mgr = NULL,
        .running              = true,
        .fractional_scale     = 0,
        .result               = (struct rect){-1, -1, -1, -1},
        .initial_area         = (struct rect){-1, -1, -1, -1},
        .home_row =
            (char *[]){"", "", "", "", "", "", "", "", "", "",
                       "", "", "", "", "", "", "", "", "", "",
                       "", "", "", "", "", "", "", ""},
        .click = CLICK_NONE,
    };

    config_set_default(&state.config);
    struct config_loader config_loader;
    config_loader_init(&config_loader, &state.config);

    static struct option long_options[] = {
        {"help", no_argument, 0, 'h'},
        {"help-config", no_argument, 0, 'H'},
        {"version", no_argument, 0, 'v'},
        {"restrict", required_argument, 0, 'r'},
        {"config", required_argument, 0, 'c'},
        {"output", required_argument, 0, 'O'},
        {"only-print", no_argument, 0, 'p'},
        {"drag", no_argument, 0, 'd'},
        {NULL, 0, NULL, 0}
    };

    int    num_cli_configs      = 0;
    char **cli_configs          = malloc(10 * sizeof(char*));
    int    cli_configs_len      = 10;
    int    option_char          = 0;
    int    option_index         = 0;
    char  *config_filename      = NULL;
    char  *selected_output_name = NULL;
    bool   only_print           = false;
    while ((option_char = getopt_long(
                argc, argv, "hvr:o:c:O:Rpd", long_options, &option_index
            )) != -1) {
        switch (option_char) {
        case 'h':
            print_usage();
            config_free_values(&state.config);
            return 0;

        case 'v':
            print_version();
            config_free_values(&state.config);
            return 0;

        case 'r':
            if (sscanf(
                    optarg, "%dx%d+%d+%d", &state.initial_area.w,
                    &state.initial_area.h, &state.initial_area.x,
                    &state.initial_area.y
                ) != 4) {
                LOG_ERR("Could not parse --restrict argument.");
                return 1;
            }
            break;

        case 'o':
            if (num_cli_configs >= cli_configs_len) {
                cli_configs_len += 10;
                cli_configs =
                    realloc(cli_configs, cli_configs_len * sizeof(char*));
            }
            cli_configs[num_cli_configs++] = optarg;
            break;

        case 'c':
            config_filename = strdup(optarg);
            break;

        case 'H':
            print_default_config();
            config_free_values(&state.config);
            return 0;

        case 'O':
            selected_output_name = strdup(optarg);
            break;

        case 'p':
            only_print = true;
            break;

        case 'd':
            // The chain runs twice: once to pick where to press, once to pick
            // where to release.
            state.drag.phase = DRAG_PHASE_START;
            break;

        default:
            LOG_ERR("Unknown argument.");
            config_free_values(&state.config);
            return 1;
        }
    }

    int err = config_loader_load_file(&config_loader, config_filename);
    if (err) {
        LOG_ERR("Failed to read configuration file.");
        return 1;
    }
    if (config_filename != NULL) {
        free(config_filename);
        config_filename = NULL;
    }

    for (int i = 0; i < num_cli_configs; i++) {
        if (config_loader_load_cli_param(&config_loader, cli_configs[i])) {
            return 1;
        }
    }
    free(cli_configs);
    cli_configs = NULL;

    if (state.config.general.home_row_keys != NULL) {
        state.home_row = state.config.general.home_row_keys;
    }

    if (load_modes(&state, state.config.general.modes) != 0) {
        LOG_ERR("Could not load modes.");
        return 1;
    }

    state.only_print      = only_print;
    state.keyboard_grab   = true;
    state.hypr_events.fd  = -1;

    // Replace any already-running instance so we never stack overlays.
    if (!only_print) {
        install_signal_handlers();
        terminate_other_instances();
    }

    wl_list_init(&state.outputs);
    wl_list_init(&state.seats);

    state.wl_display = wl_display_connect(NULL);
    if (state.wl_display == NULL) {
        LOG_ERR("Failed to connect to Wayland compositor.");
        return 1;
    }

    state.wl_registry = wl_display_get_registry(state.wl_display);
    if (state.wl_registry == NULL) {
        LOG_ERR("Failed to get Wayland registry.");
        return 1;
    }

    wl_registry_add_listener(state.wl_registry, &wl_registry_listener, &state);
    wl_display_roundtrip(state.wl_display);

    if (state.wl_compositor == NULL) {
        LOG_ERR("Failed to get wl_compositor object.");
        return 1;
    }

    if (state.wl_shm == NULL) {
        LOG_ERR("Failed to get wl_shm object.");
        return 1;
    }

    if (state.wl_layer_shell == NULL) {
        LOG_ERR("Failed to get zwlr_layer_shell_v1 object.");
        return 1;
    }

    if (state.wl_virtual_pointer_mgr == NULL && !only_print) {
        LOG_ERR("Failed to get wlr_virtual_pointer_manager_v1 object.");
        return 1;
    }

    if (state.xdg_output_manager == NULL) {
        LOG_ERR("Failed to get xdg_output_manager object.");
        return 1;
    }

    if (state.wp_viewporter == NULL) {
        LOG_ERR("Failed to get wp_viewporter object.");
        return 1;
    }

    load_xdg_outputs(&state);

    // This round trip should load the keymap which is needed to determine the
    // home row keys.
    wl_display_roundtrip(state.wl_display);

    if (selected_output_name) {
        state.current_output =
            find_output_by_name(&state, selected_output_name);

        if (!state.current_output) {
            LOG_ERR("Could not find output '%s'.", selected_output_name);
            return 1;
        }

        free(selected_output_name);
        selected_output_name = NULL;
    } else if (state.initial_area.w != -1) {
        state.current_output =
            find_output_from_rect(&state, &state.initial_area);

        if (!state.current_output) {
            LOG_ERR("Could not find output containing given area.");
            return 1;
        }

        state.initial_area.x -= state.current_output->x;
        state.initial_area.y -= state.current_output->y;
    }

    // Keys from a Hyprland submap instead of a keyboard grab, so the focused
    // window keeps focus (and its popups stay open). Falls back to the grab
    // if Hyprland is not reachable.
    const char *hypr_submap = state.config.general.hypr_submap;
    if (hypr_submap != NULL && hypr_submap[0] != '\0') {
        if (hypr_events_connect(&state.hypr_events)) {
            state.keyboard_grab = false;
        } else {
            LOG_WARN(
                "Could not connect to Hyprland events; using a keyboard grab."
            );
        }
    }

    surface_buffer_pool_init(&state.surface_buffer_pool);

    state.wl_surface = wl_compositor_create_surface(state.wl_compositor);
    wl_surface_add_listener(state.wl_surface, &surface_listener, &state);
    state.wl_layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        state.wl_layer_shell, state.wl_surface,
        state.current_output == NULL ? NULL : state.current_output->wl_output,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "selection"
    );
    zwlr_layer_surface_v1_add_listener(
        state.wl_layer_surface, &wl_layer_surface_listener, &state
    );
    zwlr_layer_surface_v1_set_exclusive_zone(state.wl_layer_surface, -1);
    zwlr_layer_surface_v1_set_anchor(
        state.wl_layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                    ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT |
                                    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                    ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
    );
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        state.wl_layer_surface,
        state.keyboard_grab
            ? ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
            : ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE
    );

    struct wp_fractional_scale_v1 *fractional_scale = NULL;
    if (state.fractional_scale_mgr) {
        fractional_scale = wp_fractional_scale_manager_v1_get_fractional_scale(
            state.fractional_scale_mgr, state.wl_surface
        );
        wp_fractional_scale_v1_add_listener(
            fractional_scale, &fractional_scale_listener, &state
        );
    }

    state.wp_viewport =
        wp_viewporter_get_viewport(state.wp_viewporter, state.wl_surface);

    struct wl_region *wl_region =
        wl_compositor_create_region(state.wl_compositor);
    wl_region_add(wl_region, 0, 0, 0, 0);
    wl_surface_set_input_region(state.wl_surface, wl_region);

    wl_surface_commit(state.wl_surface);

    bool in_submap = false;
    if (!state.keyboard_grab) {
        in_submap = hypr_set_submap(hypr_submap);
        if (!in_submap) {
            // Without the submap no keys would ever reach us (e.g. it is not
            // defined in the Hyprland config), so take the grab after all.
            LOG_WARN("Falling back to a keyboard grab.");
            hypr_events_close(&state.hypr_events);
            state.keyboard_grab = true;
            zwlr_layer_surface_v1_set_keyboard_interactivity(
                state.wl_layer_surface,
                ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
            );
            wl_surface_commit(state.wl_surface);
        }
    }

    run_event_loop(&state);

    // Give the keyboard back before clicking, so nothing typed afterwards is
    // swallowed.
    if (in_submap) {
        hypr_set_submap("reset");
    }
    hypr_events_close(&state.hypr_events);

    wp_viewport_destroy(state.wp_viewport);

    zwlr_layer_surface_v1_destroy(state.wl_layer_surface);
    wl_surface_destroy(state.wl_surface);
    wl_region_destroy(wl_region);

    surface_buffer_pool_destroy(&state.surface_buffer_pool);
    wl_display_roundtrip(state.wl_display);

    int status_code = 0;
    if (state.result.x != -1) {
        print_result(&state);
        if (!only_print) {
            if (state.click == CLICK_DRAG) {
                // The overlay is gone by now, so the release lands on the
                // window underneath without any grab to work around.
                drag_end(
                    &state, state.result.x + state.result.w / 2,
                    state.result.y + state.result.h / 2
                );
            } else {
                move_pointer(
                    &state, state.result.x + state.result.w / 2,
                    state.result.y + state.result.h / 2, state.click
                );
            }
        }
    } else {
        status_code = state.config.general.cancellation_status_code;
    }

    // Cancelled part way through a drag -- `Esc`, a signal, a mode that never
    // entered. Put the button back down where it was picked up rather than
    // leaving the seat with it held.
    drag_abort(&state);

    if (state.wl_virtual_pointer_mgr != NULL) {
        zwlr_virtual_pointer_manager_v1_destroy(state.wl_virtual_pointer_mgr);
    }

    free_seats(&state.seats);
    free_outputs(&state.outputs);

    zxdg_output_manager_v1_destroy(state.xdg_output_manager);

    if (state.fractional_scale_mgr) {
        wp_fractional_scale_v1_destroy(fractional_scale);
        wp_fractional_scale_manager_v1_destroy(state.fractional_scale_mgr);
    }

    wp_viewporter_destroy(state.wp_viewporter);
    wl_shm_destroy(state.wl_shm);
    wl_compositor_destroy(state.wl_compositor);
    wl_registry_destroy(state.wl_registry);
    zwlr_layer_shell_v1_destroy(state.wl_layer_shell);

#if OPENCV_ENABLED
    if (state.wl_screencopy_manager) {
        zwlr_screencopy_manager_v1_destroy(state.wl_screencopy_manager);
    }
#endif

    wl_display_disconnect(state.wl_display);

    config_free_values(&state.config);
    free_mode_states(&state);

#if DEBUG
    cairo_debug_reset_static_data();
#endif

    return status_code;
}
