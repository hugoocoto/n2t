#ifndef N2T_ORIGIN_H
#define N2T_ORIGIN_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "n2t_theme.h"

static inline uint32_t n2t_badge_fg(uint32_t fg, uint32_t bg)
{
    double back = n2t_luminance(bg) + 0.05, front = n2t_luminance(fg) + 0.05;
    if ((fg & 255) == 255 && (front >= 4.5 * back || back >= 4.5 * front)) return fg;
    uint32_t light = n2t_theme_gogh().tab_fg;
    if (n2t_luminance(light) + 0.05 >= 4.5 * back) return light;
    return back >= 4.5 * 0.05 ? 0x000000ffu : 0xffffffffu;
}

typedef enum { N2T_ORIGIN_UNKNOWN, N2T_ORIGIN_LOCAL, N2T_ORIGIN_REMOTE } n2t_origin_kind;

typedef struct {
    char label[516]; /* Transport, space and the client's 511-byte authority. */
    uint32_t color;
    bool read_only;
    n2t_origin_kind kind;
} n2t_origin;

static inline uint32_t n2t_origin_remote_color(const char *key, size_t len)
{
    static const uint32_t palette[] = {
        0x315CA8FF, 0x7846A8FF, 0xA04B16FF, 0x006B80FF, 0xA13568FF, 0x5552A5FF
    };
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < len; ++i)
        hash = (hash ^ (unsigned char)key[i]) * 16777619u;
    return palette[hash % (sizeof palette / sizeof *palette)];
}

static inline n2t_origin n2t_origin_parse(const char *uri, bool read_only)
{
    n2t_origin unknown = {"? UNKNOWN", 0x596273FF, read_only, N2T_ORIGIN_UNKNOWN};
    if (!uri) return unknown;
    for (const unsigned char *p = (const unsigned char *)uri; *p; ++p)
        if (*p < 32 || *p == 127) return unknown;
    if (!strcmp(uri, "unix://") || !strncmp(uri, "unix:///", 8))
        return (n2t_origin){"LOCAL", 0x237A57FF, read_only, N2T_ORIGIN_LOCAL};

    bool ssh = !strncmp(uri, "ssh://", 6), tcp = !strncmp(uri, "tcp://", 6);
    const char *prefix = ssh ? "SSH " : tcp ? "TCP " :
                         !strncmp(uri, "ws://", 5) ? "WS " :
                         !strncmp(uri, "wss://", 6) ? "WSS " : NULL;
    if (!prefix) return unknown;
    const char *start = strstr(uri, "://") + 3;
    const char *end = start + strcspn(start, "/");
    if (end == start || end - start >= 512) return unknown;

    const char *name = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    const char *host = start, *at = memchr(start, '@', end - start);
    if (at) {
        if (!ssh || at == start || start + strspn(start, name) != at) return unknown;
        host = at + 1;
    }
    const char *port;
    const char *colon = ssh ? memchr(host, ':', end - host) : NULL;
    if (*host == '[' || (colon && memchr(colon + 1, ':', end - colon - 1))) {
        bool bracketed = *host == '[';
        const char *first = bracketed ? host + 1 : host;
        const char *last = bracketed ? memchr(first, ']', end - first) : end;
        char address[INET6_ADDRSTRLEN];
        struct in6_addr ip;
        if (!last || (size_t)(last - first) >= sizeof address) return unknown;
        memcpy(address, first, last - first);
        address[last - first] = 0;
        if (inet_pton(AF_INET6, address, &ip) != 1) return unknown;
        port = bracketed ? last + 1 : end;
    } else {
        port = host + strspn(host, name);
        if (port == host || *host == '-' || *host == '.' || port[-1] == '-') return unknown;
        for (const char *p = host + 1; p < port; ++p)
            if (p[-1] == '.' && (*p == '.' || *p == '-')) return unknown;
    }
    if (port != end) {
        if (*port++ != ':') return unknown;
        unsigned value = 0;
        for (; port < end; ++port) {
            if (*port < '0' || *port > '9') return unknown;
            value = value * 10 + (*port - '0');
            if (value > UINT16_MAX) return unknown;
        }
        if (!value) return unknown;
    } else if (tcp) return unknown;

    n2t_origin result = {"", n2t_origin_remote_color(uri, end - uri), read_only, N2T_ORIGIN_REMOTE};
    strcpy(result.label, prefix);
    memcpy(result.label + strlen(prefix), start, end - start);
    return result;
}

#endif
