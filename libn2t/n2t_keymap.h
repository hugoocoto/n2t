#pragma once
#include "n2t_proto.h"
#include <stdbool.h>

enum { N2T_LAYOUT_KEYS = 49, N2T_LAYOUT_BYTES = N2T_LAYOUT_KEYS * 16 };

static inline unsigned n2t_layout_hid(unsigned i)
{
    return i < 36 ? i + 4 : i < 42 ? i + 8 : i < 48 ? i + 9 : 100;
}

static inline bool n2t_layout_scalar(uint32_t c)
{
    return c >= 32 && (c < 127 || c >= 160) && (c < 0xd800 || c > 0xdfff) && c <= 0x10ffff;
}

static inline uint32_t n2t_layout_get(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static inline bool n2t_valid_keymap(n2t_bytes levels)
{
    if (levels.len != N2T_LAYOUT_BYTES || !levels.data) return false;
    bool base = false;
    for (unsigned i = 0; i < levels.len; i += 4) {
        uint32_t c = n2t_layout_get(levels.data + i);
        if (c && !n2t_layout_scalar(c)) return false;
        if (!(i % 16) && c) base = true;
    }
    return base;
}
