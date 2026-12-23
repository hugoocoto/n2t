#include "../plugins/keymap.h"
#include <assert.h>

int main(void)
{
    uint8_t bytes[N2T_LAYOUT_BYTES] = {0};
    n2t_bytes levels = {bytes, sizeof bytes};
    assert(!n2t_valid_keymap(levels));
    bytes[0] = 'q';
    bytes[4] = 'Q';
    bytes[8] = '@';
    bytes[12] = 0xac;
    bytes[13] = 0x20;
    assert(!n2t_valid_keymap((n2t_bytes){bytes, sizeof bytes - 1}));
    bytes[1] = 0xd8;
    assert(!n2t_valid_keymap(levels));
    bytes[1] = 0;
    bytes[3] = 1;
    assert(!n2t_valid_keymap(levels));
    bytes[3] = 0;
    char *source = layout_source(levels, &altgr);
    assert(source && altgr && !right_alt);
    struct xkb_keymap *map = compile_keymap(source);
    assert(map);
    struct xkb_state *state = xkb_state_new(map);
    assert(state);
    xkb_keycode_t code = xkb_keymap_key_by_name(map, hid_names[4]);
    assert(xkb_state_key_get_one_sym(state, xkb_keymap_key_by_name(map, "AB05")) == XKB_KEY_NoSymbol);
    assert(xkb_state_key_get_one_sym(state, xkb_keymap_key_by_name(map, "RTRN")) == XKB_KEY_Return);
    assert(code == 38 && xkb_state_key_get_utf32(state, code) == 'q');
    xkb_state_update_key(state, xkb_keymap_key_by_name(map, "RALT"), XKB_KEY_DOWN);
    assert(xkb_state_key_get_utf32(state, code) == '@');
    xkb_state_update_key(state, xkb_keymap_key_by_name(map, "LFSH"), XKB_KEY_DOWN);
    assert(xkb_state_key_get_utf32(state, code) == 0x20ac);
    memcpy(layout, bytes, sizeof layout);
    assert(!layout_source(levels, &altgr));
    xkb_state_unref(state);
    xkb_keymap_unref(map);
    free(source);

    bytes[0] = 'a';
    bytes[4] = 'A';
    memset(bytes + 8, 0, 8);
    source = layout_source(levels, &altgr);
    assert(source && !altgr && strstr(source, "NoSymbol, NoSymbol"));
    map = compile_keymap(source);
    assert(map);
    state = xkb_state_new(map);
    assert(state && xkb_state_key_get_utf32(state, code) == 'a');
    xkb_state_update_key(state, xkb_keymap_key_by_name(map, "LCTL"), XKB_KEY_DOWN);
    assert(xkb_state_key_get_one_sym(state, code) == XKB_KEY_a);
    xkb_state_unref(state);
    xkb_keymap_unref(map);
    free(source);
    return 0;
}
