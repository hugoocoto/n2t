#ifndef N2T_THEME_H
#define N2T_THEME_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Hugo Coto's Gogh palette in protocol order (0xRRGGBBAA). */
#define N2T_GOGH_BASE00 0x141617FFu
#define N2T_GOGH_BASE01 0x282828FFu
#define N2T_GOGH_BASE02 0x1D2021FFu
#define N2T_GOGH_BASE03 0x928374FFu
#define N2T_GOGH_BASE04 0xA89984FFu
#define N2T_GOGH_BASE05 0xD4BE98FFu
#define N2T_GOGH_BASE06 0xDDC7A1FFu
#define N2T_GOGH_BASE07 0xFFFFFFFFu
#define N2T_GOGH_BASE08 0xEA6962FFu
#define N2T_GOGH_BASE09 0xE78A4EFFu
#define N2T_GOGH_BASE0A 0xD8A657FFu
#define N2T_GOGH_BASE0B 0xA9B665FFu
#define N2T_GOGH_BASE0C 0x89B482FFu
#define N2T_GOGH_BASE0D 0x7DAEA3FFu
#define N2T_GOGH_BASE0E 0xD3869BFFu
#define N2T_GOGH_BASE0F 0x4B5F9BFFu

#define N2T_ORIGIN_RO_COLOR 0xA33B32FFu

typedef struct n2t_theme {
    uint32_t base[16];
    uint32_t bg, fg, cursor, border, accent, selection, status_bg, status_fg;
    uint32_t tab_bg, tab_active, tab_inactive, tab_fg, tab_pin, readonly_badge;
} n2t_theme;

static inline void n2t_theme_apply_base(n2t_theme *t)
{
    t->bg = t->base[0];
    t->fg = t->base[5];
    t->cursor = t->base[6];
    /* Custom Base16 palettes supply fallbacks. Explicit semantic slots apply last. */
    t->border = t->base[3] == N2T_GOGH_BASE03 ? 0x2c2a26ffu : t->base[3];
    t->accent = t->base[0xD] == N2T_GOGH_BASE0D ? 0xdf91acffu : t->base[0xD];
    t->selection = t->base[2];
    t->status_bg = t->base[1];
    t->status_fg = t->base[5];
    t->tab_bg = t->base[1] == N2T_GOGH_BASE01 ? 0x161615ffu : t->base[1];
    t->tab_active = t->base[0xF] == N2T_GOGH_BASE0F ? 0x262522ffu : t->base[0xF];
    t->tab_inactive = t->base[2] == N2T_GOGH_BASE02 ? t->tab_bg : t->base[2];
    t->tab_fg = t->base[7] == N2T_GOGH_BASE07 ? 0xf5eedbffu : t->base[7];
    t->tab_pin = t->base[0xB];
    t->readonly_badge = N2T_ORIGIN_RO_COLOR;
}

static inline n2t_theme n2t_theme_gogh(void)
{
    n2t_theme t = { .base = {
        N2T_GOGH_BASE00, N2T_GOGH_BASE01, N2T_GOGH_BASE02, N2T_GOGH_BASE03,
        N2T_GOGH_BASE04, N2T_GOGH_BASE05, N2T_GOGH_BASE06, N2T_GOGH_BASE07,
        N2T_GOGH_BASE08, N2T_GOGH_BASE09, N2T_GOGH_BASE0A, N2T_GOGH_BASE0B,
        N2T_GOGH_BASE0C, N2T_GOGH_BASE0D, N2T_GOGH_BASE0E, N2T_GOGH_BASE0F,
    } };
    n2t_theme_apply_base(&t);
    return t;
}

static inline double n2t_linear_channel(uint32_t channel)
{
    double c = (channel & 255) / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static inline double n2t_luminance(uint32_t color)
{
    return 0.2126 * n2t_linear_channel(color >> 24) +
           0.7152 * n2t_linear_channel(color >> 16) +
           0.0722 * n2t_linear_channel(color >> 8);
}

/* Plugin values use the same normalized name=RRGGBBAA format as N2T_THEME. */
static inline bool n2t_color_override(const char *colors, const char *name, uint32_t *field)
{
    size_t len = strlen(name);
    for (const char *p = colors, *end; p && *p; p = *end ? end + 1 : end) {
        end = p + strcspn(p, ",");
        if ((size_t)(end - p) != len + 9 || memcmp(p, name, len) || p[len] != '=' ||
            strspn(p + len + 1, "0123456789abcdefABCDEF") != 8) continue;
        *field = (uint32_t)strtoul(p + len + 1, NULL, 16);
        return true;
    }
    return false;
}

static inline n2t_theme n2t_theme_parse(const char *s)
{
    n2t_theme t = n2t_theme_gogh();
    if (!s || !*s) return t;
    struct { const char *name; uint32_t *field; const char *hex; } slots[] = {
#define SLOT(key) {#key, &t.key, NULL}
        SLOT(bg), SLOT(fg), SLOT(cursor), SLOT(border), SLOT(accent), SLOT(selection),
        SLOT(status_bg), SLOT(status_fg), SLOT(tab_bg), SLOT(tab_active),
        SLOT(tab_inactive), SLOT(tab_fg), SLOT(tab_pin),
#undef SLOT
    };
    const char *digits = "0123456789abcdefABCDEF";
    for (const char *p = s, *end; *p; p = *end ? end + 1 : end) {
        end = p + strcspn(p, ",");
        const char *eq = memchr(p, '=', (size_t)(end - p));
        if (!eq || end - eq != 9 || strspn(eq + 1, digits) != 8) continue;
        size_t len = (size_t)(eq - p);
        if (len == 6 && !memcmp(p, "base0", 5) && strchr(digits, p[5]))
            t.base[strtoul(p + 5, NULL, 16)] = (uint32_t)strtoul(eq + 1, NULL, 16);
        else
            for (size_t i = 0; i < sizeof slots / sizeof *slots; ++i)
                if (strlen(slots[i].name) == len && !memcmp(p, slots[i].name, len))
                    slots[i].hex = eq + 1;
    }
    n2t_theme_apply_base(&t);
    for (size_t i = 0; i < sizeof slots / sizeof *slots; ++i)
        if (slots[i].hex) *slots[i].field = (uint32_t)strtoul(slots[i].hex, NULL, 16);
    return t;
}

static inline n2t_theme n2t_theme_env(void)
{
    return n2t_theme_parse(getenv("N2T_THEME"));
}

#ifndef __EMSCRIPTEN__
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include "n2t_stat_internal.h"

typedef struct {
    char data[8192 + 1];
    const char *theme, *gui_colors, *term_colors, *selection, *font_path, *font_size, *hide_mouse;
} n2t_live_config;

static inline int n2t_live_read(const char *path, struct stat *last, n2t_live_config *cfg)
{
    if (!path) return 0;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uintmax_t)st.st_size >= sizeof cfg->data ||
        (st.st_dev == last->st_dev && st.st_ino == last->st_ino && st.st_size == last->st_size &&
         st.st_mtim.tv_sec == last->st_mtim.tv_sec && st.st_mtim.tv_nsec == last->st_mtim.tv_nsec)) {
        close(fd);
        return 0;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return 0;
    }
    char data[sizeof cfg->data];
    size_t n = fread(data, 1, sizeof data, f);
    bool complete = feof(f) && !ferror(f) && n == (size_t)st.st_size;
    fclose(f);
    if (!complete || memchr(data, 0, n)) return 0;
    memcpy(cfg->data, data, n);
    cfg->data[n] = 0;
    cfg->gui_colors = cfg->term_colors = NULL;
    cfg->theme = cfg->selection = cfg->font_path = cfg->font_size = cfg->hide_mouse = NULL;
    char *save;
    for (char *key = strtok_r(cfg->data, "\n", &save); key; key = strtok_r(NULL, "\n", &save)) {
        char *value = strchr(key, '=');
        if (!value) continue;
        *value++ = 0;
        if (!strcmp(key, "N2T_THEME")) cfg->theme = value;
        else if (!strcmp(key, "N2T_GUI_COLORS")) cfg->gui_colors = value;
        else if (!strcmp(key, "N2T_TERM_COLORS")) cfg->term_colors = value;
        else if (!strcmp(key, "N2T_TERM_SELECTION")) cfg->selection = value;
        else if (!strcmp(key, "N2T_TERM_FONT_PATH")) cfg->font_path = value;
        else if (!strcmp(key, "N2T_TERM_FONT_SIZE")) cfg->font_size = value;
        else if (!strcmp(key, "N2T_TERM_HIDE_MOUSE")) cfg->hide_mouse = value;
    }
    *last = st;
    return 1;
}
#endif

static inline uint8_t n2t_rgba_r(uint32_t c) { return (uint8_t)(c >> 24); }
static inline uint8_t n2t_rgba_g(uint32_t c) { return (uint8_t)(c >> 16); }
static inline uint8_t n2t_rgba_b(uint32_t c) { return (uint8_t)(c >> 8); }
static inline uint8_t n2t_rgba_a(uint32_t c) { return (uint8_t)c; }

#endif
