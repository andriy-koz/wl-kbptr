// SPDX-License-Identifier: GPL-3.0-only

#include "hypr_input.h"

#include "log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int hypr_connect(const char *socket_name) {
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    const char *signature   = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (runtime_dir == NULL || signature == NULL) {
        return -1;
    }

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int                n    = snprintf(
        addr.sun_path, sizeof(addr.sun_path), "%s/hypr/%s/%s", runtime_dir,
        signature, socket_name
    );
    if (n < 0 || (size_t)n >= sizeof(addr.sun_path)) {
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd == -1) {
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        close(fd);
        return -1;
    }

    return fd;
}

bool hypr_events_connect(struct hypr_events *ev) {
    ev->len = 0;
    ev->fd  = hypr_connect(".socket2.sock");
    return ev->fd != -1;
}

void hypr_events_close(struct hypr_events *ev) {
    if (ev->fd != -1) {
        close(ev->fd);
        ev->fd = -1;
    }
}

bool hypr_events_read(
    struct hypr_events *ev, void (*on_key)(void *data, const char *name),
    void *data
) {
    ssize_t n = read(ev->fd, ev->buf + ev->len, sizeof(ev->buf) - ev->len - 1);
    if (n == -1) {
        return errno == EINTR || errno == EAGAIN;
    }
    if (n == 0) {
        return false;
    }
    ev->len += (size_t)n;
    ev->buf[ev->len] = '\0';

    const size_t prefix_len = strlen(HYPR_EVENT_PREFIX);
    char        *line       = ev->buf;
    char        *nl;
    while ((nl = strchr(line, '\n')) != NULL) {
        *nl = '\0';
        if (strncmp(line, HYPR_EVENT_PREFIX, prefix_len) == 0) {
            on_key(data, line + prefix_len);
        }
        line = nl + 1;
    }

    // Keep the incomplete tail. A line longer than the whole buffer is not one
    // of ours, so drop it rather than stalling.
    size_t rest = ev->len - (size_t)(line - ev->buf);
    if (rest == sizeof(ev->buf) - 1) {
        rest = 0;
    }
    memmove(ev->buf, line, rest);
    ev->len = rest;
    return true;
}

bool hypr_set_submap(const char *name) {
    int fd = hypr_connect(".socket.sock");
    if (fd == -1) {
        LOG_ERR("Could not connect to the Hyprland socket.");
        return false;
    }

    char request[256];
    int  n = snprintf(
        request, sizeof(request), "dispatch hl.dsp.submap(\"%s\")", name
    );
    bool ok = n > 0 && (size_t)n < sizeof(request) &&
              write(fd, request, (size_t)n) == n;

    char reply[256] = {0};
    if (ok) {
        ssize_t r = read(fd, reply, sizeof(reply) - 1);
        ok        = r >= 2 && strncmp(reply, "ok", 2) == 0;
    }
    close(fd);

    if (!ok) {
        LOG_ERR("Could not switch Hyprland to submap '%s': %s", name, reply);
    }
    return ok;
}
