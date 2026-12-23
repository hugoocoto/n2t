#pragma once
#include "n2t_keymap.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xkbcommon/xkbcommon.h>

/* USB keyboard page in physical XKB key names, independent of layout. */
static const char *const hid_names[] = {
    [4] = "AC01", "AB05", "AB03", "AC03", "AD03", "AC04", "AC05", "AC06", "AD08", "AC07", "AC08",
    "AC09",       "AB07", "AB06", "AD09", "AD10", "AD01", "AD04", "AC02", "AD05", "AD07", "AB04",
    "AD02",       "AB02", "AD06", "AB01", "AE01", "AE02", "AE03", "AE04", "AE05", "AE06", "AE07",
    "AE08",       "AE09", "AE10", "RTRN", "ESC",  "BKSP", "TAB",  "SPCE", "AE11", "AE12", "AD11",
    "AD12",       "BKSL", "BKSL", "AC10", "AC11", "TLDE", "AB08", "AB09", "AB10", "CAPS", "FK01",
    "FK02",       "FK03", "FK04", "FK05", "FK06", "FK07", "FK08", "FK09", "FK10", "FK11", "FK12",
    "PRSC",       "SCLK", "PAUS", "INS",  "HOME", "PGUP", "DELE", "END",  "PGDN", "RGHT", "LEFT",
    "DOWN",       "UP",   "NMLK", "KPDV", "KPMU", "KPSU", "KPAD", "KPEN", "KP1",  "KP2",  "KP3",
    "KP4",        "KP5",  "KP6",  "KP7",  "KP8",  "KP9",  "KP0",  "KPDL", "LSGT", "MENU", [224] = "LCTL",
    "LFSH",       "LALT", "LWIN", "RCTL", "RTSH", "RALT", "RWIN"};

static uint8_t layout[N2T_LAYOUT_BYTES];
static bool altgr, right_alt;

static struct xkb_keymap *compile_keymap(const char *source)
{
    struct xkb_context *ctx = xkb_context_new(0);
    if (!ctx) return NULL;
    struct xkb_keymap *map = source ?
        xkb_keymap_new_from_string(ctx, source, XKB_KEYMAP_FORMAT_TEXT_V1, 0) :
        xkb_keymap_new_from_names(ctx, NULL, 0);
    xkb_context_unref(ctx);
    return map;
}

static char *layout_source(n2t_bytes levels, bool *third)
{
    if (!n2t_valid_keymap(levels) || !memcmp(layout, levels.data, sizeof layout)) return NULL;
    char *source = NULL;
    size_t size;
    FILE *f = open_memstream(&source, &size);
    if (!f) return NULL;
    /* Only local includes, physical key names and numeric keysyms enter XKB syntax. */
    fputs("xkb_keymap { xkb_keycodes { include \"evdev+aliases(qwerty)\" }; "
          "xkb_types { include \"complete\" }; xkb_compatibility { include \"complete\" }; "
          "xkb_symbols { include \"pc+us+inet(evdev)\" ", f);
    *third = false;
    for (unsigned i = 0; i < N2T_LAYOUT_KEYS; i++) {
        const uint8_t *p = levels.data + i * 16;
        xkb_keysym_t sym[4];
        for (unsigned j = 0; j < 4; j++)
            sym[j] = xkb_utf32_to_keysym(n2t_layout_get(p + j * 4));
        if (!sym[0] && !sym[1] && !sym[2] && !sym[3]) continue;
        if ((sym[2] && sym[2] != sym[0]) || (sym[3] && sym[3] != sym[1])) *third = true;
        fprintf(f, "replace key <%s> { [ ", hid_names[n2t_layout_hid(i)]);
        for (unsigned j = 0; j < 4; j++) {
            if (j) fputs(", ", f);
            /* xkbcomp interprets numeric zero as the digit key. */
            if (sym[j]) fprintf(f, "0x%x", sym[j]);
            else fputs("NoSymbol", f);
        }
        fputs(" ] }; ", f);
    }
    if (*third) fputs("include \"level3(ralt_switch)\" ", f);
    fputs("}; };", f);
    int failed = ferror(f);
    if (fclose(f) || failed) {
        free(source);
        return NULL;
    }
    return source;
}
