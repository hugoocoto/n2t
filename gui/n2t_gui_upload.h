#ifndef N2T_GUI_UPLOAD_H
#define N2T_GUI_UPLOAD_H

#include "n2t_paste.h"
#include "n2t_transport.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>

enum { UPLOAD_MAX = 25 * 1024 * 1024 };

typedef struct {
    n2t_transport *ssh;
    char directory[4096];
    unsigned serial;
    char name[256];
    char header[288];
    Uint8 *data;
    size_t header_len, header_sent, size, sent, received;
    Uint64 deadline;
    bool target_lost;
    SDL_Scancode consumed;
    SDL_Keycode pending_text;
} gui_upload;

/* One private directory per viewer. The command never contains user data.
 * Wait for a receipt before sending another header or the empty quit line. */
static const char upload_command[] =
    "sh -c 'set -eC; umask 077; tmp=/tmp; "
    "case $TMPDIR in /*) tmp=$TMPDIR ;; "
    "*) case $PREFIX in /*) if [ -d \"$PREFIX/tmp\" ]; then tmp=$PREFIX/tmp; fi ;; esac ;; esac; "
    "d=$(mktemp -d \"${tmp%/}/n2t.XXXXXXXXXX\"); "
    "cleanup() { rm -rf -- \"$d\"; }; trap cleanup 0; trap \"exit 1\" HUP INT TERM; "
    "chmod 700 \"$d\"; "
    "while read -r size name && [ -n \"$size\" ]; do "
    "f=$d/$name; if [ \"$size\" -eq 0 ]; then : > \"$f\"; else head -c \"$size\" > \"$f\"; fi; "
    "[ \"$(wc -c < \"$f\")\" -eq \"$size\" ] || exit 1; "
    "printf \"%s\\n\" \"$d\"; done'";

static bool shell_quote(char *dst, size_t cap, const char *src)
{
    if (cap < 3) return false;
    *dst++ = '\'';
    cap -= 3;
    for (; *src; ++src) {
        size_t n = *src == '\'' ? 4 : 1;
        if (n > cap) return false;
        memcpy(dst, n == 4 ? "'\\''" : src, n);
        dst += n;
        cap -= n;
    }
    *dst++ = '\'';
    *dst = 0;
    return true;
}

static void upload_name(gui_upload *u, const char *base)
{
    int prefix = snprintf(u->name, sizeof u->name, "%u-", ++u->serial);
    char *p = u->name + prefix;
    SDL_strlcpy(p, base, sizeof u->name - prefix);
    for (; *p; ++p)
        if (!SDL_isalnum((unsigned char)*p) && !strchr("._-", *p)) *p = '_';
}

static void upload_drop(gui_upload *u)
{
    n2t_transport_destroy(u->ssh);
    u->ssh = NULL;
}

static void upload_close(gui_upload *u)
{
    u->header_len = u->header_sent = 0;
    if (!u->ssh) return;
    if (!u->deadline && n2t_transport_write(u->ssh, "\n", 1) == 1) {
        struct pollfd fd = {n2t_transport_get_fd(u->ssh), POLLIN, 0};
        poll(&fd, 1, 500);
    }
    upload_drop(u);
}

static int upload_write(gui_upload *u, const void *data, size_t len, size_t *sent)
{
    ssize_t n = n2t_transport_write(u->ssh, (const Uint8 *)data + *sent, len - *sent);
    if (n == -EAGAIN) return 0;
    if (n <= 0) return -EIO;
    *sent += (size_t)n;
    u->deadline = SDL_GetTicks() + 30000;
    return 0;
}

static bool upload_start(gui_upload *u, const char *host)
{
    int n = snprintf(u->header, sizeof u->header, "%zu %s\n", u->size, u->name);
    if (n <= 0 || (size_t)n >= sizeof u->header) return false;
    u->header_len = (size_t)n;
    u->header_sent = u->sent = u->received = 0;
    u->deadline = SDL_GetTicks() + 30000;
    if (u->ssh) {
        struct pollfd fds[2] = {
            {n2t_transport_get_fd(u->ssh), POLLIN, 0},
            {n2t_transport_get_write_fd(u->ssh), 0, 0},
        };
        int prc;
        do {
            prc = poll(fds, 2, 0);
        } while (prc < 0 && errno == EINTR);
        /* Only replace a cached helper before it accepts any header bytes. */
        if (!prc && !upload_write(u, u->header, u->header_len, &u->header_sent)) return true;
        upload_drop(u);
    }
    u->ssh = n2t_transport_ssh_spawn(host, upload_command);
    return u->ssh && !upload_write(u, u->header, u->header_len, &u->header_sent);
}

/* Nonblocking SSH pipes. Never type arbitrary stdout into the terminal. */
static int upload_step(gui_upload *u)
{
    if (SDL_GetTicks() >= u->deadline) return -ETIMEDOUT;
    if (u->header_sent < u->header_len)
        return upload_write(u, u->header, u->header_len, &u->header_sent);
    if (u->sent < u->size)
        return upload_write(u, u->data, u->size, &u->sent);
    ssize_t n = n2t_transport_read(u->ssh, u->directory + u->received, sizeof u->directory - u->received);
    if (n == -EAGAIN) return 0;
    if (n <= 0) return -EIO;
    if (u->directory[0] != '/') return -EPROTO;
    size_t end = u->received + n;
    bool complete = u->directory[end - 1] == '\n';
    size_t len = complete ? end - 1 : end;
    for (size_t i = u->received; i < len; ++i)
        if (SDL_iscntrl((unsigned char)u->directory[i])) return -EPROTO;
    u->received = end;
    if (!complete) return end == sizeof u->directory ? -EPROTO : 0;
    if (!n2t_paste_valid(u->directory, len)) return -EPROTO;
    u->directory[len] = 0;
    const char *base = strrchr(u->directory, '/') + 1;
    if (strncmp(base, "n2t.", 4) || strlen(base + 4) != 10) return -EPROTO;
    for (const char *p = base + 4; *p; ++p)
        if (!SDL_isalnum((unsigned char)*p)) return -EPROTO;
    return 1;
}
#endif
