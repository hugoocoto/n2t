#define main x11_main
#include "../plugins/x11/main.c"
#undef main
#include <assert.h>

static KeySym symbols[256];
static unsigned presses[3], count;
static bool down[256];

XkbDescPtr XkbGetMap(Display *d, unsigned which, unsigned device) {
    (void)d;
    (void)which;
    (void)device;
    XkbDescPtr map = XkbAllocKeyboard();
    map->min_key_code = 8;
    map->max_key_code = 202;
    assert(XkbAllocClientMap(map, XkbKeySymsMask | XkbModifierMapMask, 0) == Success);
    memset(map->map->modmap, Mod1Mask, 203);
    // Empty physical key, assigned second level, then two more spare codes.
    unsigned candidates[] = {8, 38, 200, 201, 202};
    for (unsigned i = 0; i < 5; i++) map->map->modmap[candidates[i]] = 0;
    map->map->key_sym_map[200].group_info = 1;
    map->map->key_sym_map[200].width = 2;
    map->map->syms[1] = XK_z;
    return map;
}

int XChangeKeyboardMapping(Display *d, int code, int width, KeySym *sym, int n) {
    (void)d;
    assert(width == 1 && n == 1 && !symbols[code]);
    symbols[code] = *sym;
    return 1;
}

KeyCode XKeysymToKeycode(Display *d, KeySym sym) {
    (void)d;
    assert(sym == XK_Alt_L || sym == XK_Shift_L);
    return sym == XK_Alt_L ? 64 : 50;
}

int XTestFakeKeyEvent(Display *d, unsigned code, Bool press, unsigned long delay) {
    (void)d;
    (void)delay;
    assert(down[code] != !!press);
    down[code] = press;
    if (press && symbols[code]) {
        assert(!down[50] && !down[64] && !down[108] && count < 3);
        presses[count++] = code;
    }
    return 1;
}

int main(void) {
    assert(setlocale(LC_CTYPE, "C.UTF-8"));
    uint8_t bytes[N2T_LAYOUT_BYTES] = {'q', [8] = '@'};
    key((n2t_key_event){230, N2T_MODIFIER_ALT | N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS});
    assert(down[50] && down[64] && !down[108]);
    bool third;
    char *source = layout_source((n2t_bytes){bytes, sizeof bytes}, &third);
    keymap = compile_keymap(source);
    assert(source && keymap && third);
    free(source);
    memcpy(layout, bytes, sizeof layout);
    switch_layout(third);
    assert(down[50] && down[108] && !down[64]);
    text((n2t_string){"xy☃", 5});
    assert(count == 3 && symbols[presses[0]] == XK_x && symbols[presses[1]] == XK_y &&
           symbols[presses[2]] == 0x1002603);
    assert(presses[0] == 8 && presses[1] == 201 && presses[2] == 202);
    assert(spare_key(XK_x) == 8 && !spare_key(XK_z));
    assert(spare_key(XK_y) == 201 && !spare_key(XK_w));
    assert(down[50] && down[108] && !down[64]);
    memset(symbols, 0, sizeof symbols);
    switch_layout(false);
    assert(spare_key(XK_y) == 8);
    assert(down[50] && !down[108] && down[64]);
    switch_layout(true);
    assert(down[50] && down[108] && !down[64]);
    key((n2t_key_event){230, 0, N2T_KEY_ACTION_RELEASE});
    assert(!down[50] && !down[108] && !down[64]);
    xkb_keymap_unref(keymap);
}
