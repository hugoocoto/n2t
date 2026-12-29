/* Exercise the plugin's private input dispatcher with a fake browser host. */
#define main n2t_web_main
#include "../plugins/web/main.c"
#undef main

#include <assert.h>

static void test_initial_url(void)
{
    const char *valid[][2] = {
        {"example.com", "https://example.com"},
        {"localhost:8443/a?next=http://host#b", "https://localhost:8443/a?next=http://host#b"},
        {"[::1]:443/", "https://[::1]:443/"},
        {"https://me:pw@[::1]:8443/", "https://me:pw@[::1]:8443/"},
        {"http://me@host/a?x=@:80", "http://me@host/a?x=@:80"},
        {"http://example.com/", "http://example.com/"},
        {"https://example.com/a", "https://example.com/a"},
        {"HTTP://Example.com", "HTTP://Example.com"},
    };
    for (size_t i = 0; i < sizeof valid / sizeof valid[0]; i++) {
        char *url = initial_url(valid[i][0]);
        assert(url && !strcmp(url, valid[i][1]));
        free(url);
    }
    const char *invalid[] = {
        "", "--unknown", "/path", "bad host", "https://", "http:///path",
        "https://:443", "http://:80/host", "http://user@/host", "https://user:pw@:443",
        "http://@?host", "http://[]:80", "https://[::1/path]", "https://user@#host",
        "ftp://example.com", "file:///tmp", "javascript:alert(1)", "host:bad",
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++)
        assert(!initial_url(invalid[i]));
    assert(!web_http_url("example.com"));
}

static void test_prompt_size(void)
{
    n2t_draw_builder draw, expected;
    assert(!n2t_draw_builder_init(&draw) && !n2t_draw_builder_init(&expected));
    web.frame.width = 960;
    web.frame.height = 640;
    const char *value = "https://example.com/é猫a";
    strcpy(web.prompt.value, value);
    assert(!draw_prompt(&draw, N2T_MAX_PAYLOAD_LEN));
    size_t full = draw.buf.len;
    assert(!draw_prompt(&draw, full) && draw.buf.len == full);

    for (int i = 0; i < 2; i++) {
        web.prompt_error = i ? "Invalid URL" : NULL;
        n2t_prompt tail = {.value = "猫a"};
        assert(!n2t_prompt_draw(&tail, &expected, web.frame.width, web.frame.height,
                                NULL, web.prompt_error));
        size_t limit = expected.buf.len;
        assert(!draw_prompt(&draw, limit + 1) && draw.buf.len == limit);
        assert(!memcmp(draw.buf.data, expected.buf.data, limit));
        assert(!draw_prompt(&draw, limit - 3) && draw.buf.len == limit - 3);
        assert(draw_prompt(&draw, limit - 4) == -EMSGSIZE);
        assert(!strcmp(web.prompt.value, value));
        web.frame.width = 800;
    }
    web.prompt_error = NULL;
    web.prompt.value[0] = 0;
    n2t_draw_builder_free(&expected);
    n2t_draw_builder_free(&draw);
}

static void expect_regions(const web_frame *frame, const web_rect *expected, size_t count)
{
    unsigned cursor = 0;
    web_rect tile;
    for (size_t i = 0; i < count; i++) {
        assert(web_next_region(frame, &cursor, &tile));
        assert(tile.x == expected[i].x && tile.y == expected[i].y);
        assert(tile.w == expected[i].w && tile.h == expected[i].h);
    }
    assert(!web_next_region(frame, &cursor, &tile));
}

static void test_damage(void)
{
    enum { W = 2 * WEB_TILE + 2, H = WEB_TILE + 3, STRIDE = 4 * WEB_TILE + 5 };
    const web_rect full[] = {
        {0, 0, WEB_TILE, WEB_TILE}, {WEB_TILE, 0, WEB_TILE, WEB_TILE},
        {2 * WEB_TILE, 0, 2, WEB_TILE}, {0, WEB_TILE, WEB_TILE, 3},
        {WEB_TILE, WEB_TILE, WEB_TILE, 3}, {2 * WEB_TILE, WEB_TILE, 2, 3}
    };
    const web_rect viewport = {0, 0, W, H};
    const web_rect updated[] = {{0, 0, 2 * WEB_TILE, WEB_TILE}, full[5]};
    web_frame frame = {0};
    uint8_t original[H][W][4];
    uint8_t changed[H][W][4];
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            original[y][x][0] = x;
            original[y][x][1] = y;
            original[y][x][2] = 17;
            original[y][x][3] = 255;
            memcpy(changed[y][x], (uint8_t[]){25, 50, 75, 255}, 4);
        }

    assert(web_frame_resize(&frame, W, H) == 0);
    web_paint_view(&frame, original, W - 1, H, (web_rect){0, 0, W, H});
    expect_regions(&frame, NULL, 0);
    web_paint_view(&frame, original, W, H, (web_rect){4, 5, 1, 1});
    expect_regions(&frame, &viewport, 1);
    web_clear_damage(&frame);
    expect_regions(&frame, NULL, 0);

    web_paint_view(&frame, original, W, H, viewport);
    expect_regions(&frame, NULL, 0);
    web_paint_view(&frame, changed, W, H, (web_rect){WEB_TILE - 1, -2, 2, 4});
    web_paint_view(&frame, changed, W, H, (web_rect){W - 1, H - 1, 50, 50});
    web_paint_view(&frame, changed, W, H, (web_rect){W, 0, INT_MAX, H});
    web_paint_view(&frame, changed, W, H, (web_rect){0, WEB_TILE, 0, 1});
    assert(web_frame_resize(&frame, W, H) == 0);
    assert(web_frame_resize(&frame, 0, H) == -EINVAL);
    assert(web_frame_resize(&frame, W, WEB_MAX_SIDE + 1) == -EINVAL);
    expect_regions(&frame, updated, sizeof updated / sizeof updated[0]);
    expect_regions(&frame, updated, sizeof updated / sizeof updated[0]);

    /* Check every pixel, including untouched tiles and padding in the output. */
    for (size_t i = 0; i < sizeof full / sizeof full[0]; i++) {
        web_rect tile = full[i];
        uint8_t dst[WEB_TILE][STRIDE];
        memset(dst, 0xcc, sizeof dst);
        web_copy_tile(&frame, tile, &dst[0][0], STRIDE);
        for (int row = 0; row < tile.h; row++) {
            int y = tile.y + row;
            for (int col = 0; col < tile.w; col++) {
                int x = tile.x + col;
                bool replaced = (y < 2 && (x == WEB_TILE - 1 || x == WEB_TILE)) ||
                                (x == W - 1 && y == H - 1);
                assert(memcmp(dst[row] + 4 * col,
                              replaced ? changed[y][x] : original[y][x], 4) == 0);
            }
            for (int byte = 4 * tile.w; byte < STRIDE; byte++)
                assert(dst[row][byte] == 0xcc);
        }
    }

    assert(web_frame_resize(&frame, 1, 1) == 0);
    web_paint_view(&frame, original, W, H, (web_rect){0, 0, W, H});
    expect_regions(&frame, NULL, 0);
    web_paint_view(&frame, changed, 1, 1, (web_rect){0});
    const web_rect single = {0, 0, 1, 1};
    expect_regions(&frame, &single, 1);
    uint8_t pixel[4];
    web_copy_tile(&frame, single, pixel, sizeof pixel);
    assert(memcmp(pixel, changed[0][0], sizeof pixel) == 0);
    web_frame_free(&frame);
    expect_regions(&frame, NULL, 0);
}

static void test_scroll_damage(void)
{
    enum { W = WEB_MAX_SIDE, H = WEB_TILE + 1 };
    web_frame frame = {0};
    uint8_t *pixels = calloc(W * H, 4);
    assert(pixels && !web_frame_resize(&frame, W, H));
    const web_rect viewport = {0, 0, W, H};
    web_paint_view(&frame, pixels, W, H, viewport);
    expect_regions(&frame, &viewport, 1);
    web_clear_damage(&frame);

    /* A broad invalidation changes only two distant columns. Preserve
     * the first change while a second paint arrives before presentation. */
    pixels[0] = 1;
    web_paint_view(&frame, pixels, W, H, viewport);
    pixels[4 * (W - 1)] = 2;
    pixels[4 * (W * H - 1)] = 3;
    web_paint_view(&frame, pixels, W, H, viewport);
    const web_rect spans[] = {
        {0, 0, WEB_TILE, WEB_TILE}, {W - WEB_TILE, 0, WEB_TILE, WEB_TILE},
        {W - WEB_TILE, WEB_TILE, WEB_TILE, 1}
    };
    expect_regions(&frame, spans, 3);
    assert(!memcmp(frame.view, pixels, W * H * 4));
    web_clear_damage(&frame);
    web_paint_view(&frame, pixels, W, H, viewport);
    expect_regions(&frame, NULL, 0);
    web_frame_free(&frame);
    free(pixels);
}

static void test_popup(void)
{
    enum { W = WEB_TILE + 1, H = 2 };
    const web_rect affected = {0, 0, W, H};
    const uint8_t background[] = {20, 40, 80, 255};
    const uint8_t blended[] = {40, 30, 45, 255};
    uint8_t view[H][W][4];
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            memcpy(view[y][x], background, sizeof background);
    const uint8_t popup[2][3][4] = {
        {{1, 2, 3, 255}, {4, 5, 6, 255}, {7, 8, 9, 255}},
        {{30, 10, 5, 128}, {0, 0, 0, 0}, {10, 11, 12, 255}}
    };
    web_frame frame = {0};
    assert(web_frame_resize(&frame, W, H) == 0);
    web_paint_view(&frame, view, W, H, (web_rect){0});
    web_clear_damage(&frame);
    web_set_popup(&frame, (web_rect){WEB_TILE - 1, -1, 3, 2});
    assert(web_paint_popup(&frame, popup, 3, 1) == 0);
    expect_regions(&frame, NULL, 0);
    assert(web_paint_popup(&frame, popup, 3, 2) == 0);
    expect_regions(&frame, &affected, 1);

    uint8_t pixels[H][2][4];
    const web_rect edge = {WEB_TILE - 1, 0, 2, H};
    web_copy_tile(&frame, edge, &pixels[0][0][0], sizeof pixels[0]);
    assert(memcmp(pixels[0][0], blended, 4) == 0);
    assert(memcmp(pixels[0][1], background, 4) == 0);
    assert(memcmp(pixels[1][0], background, 4) == 0);
    assert(memcmp(pixels[1][1], background, 4) == 0);

    web_clear_damage(&frame);
    web_set_popup(&frame, (web_rect){0});
    expect_regions(&frame, &affected, 1);
    web_copy_tile(&frame, edge, &pixels[0][0][0], sizeof pixels[0]);
    assert(memcmp(pixels[0][0], background, 4) == 0);
    web_frame_free(&frame);
}

static struct {
    cef_keyboard_input_event_t keys[4];
    cef_mouse_input_event_t mouse;
    cef_wheel_input_event_t wheel;
    unsigned key_count, mouse_count, wheel_count, text_count, focus_count, capture_count;
    int focused, hidden, frame_rate, invalidations;
} input;

static void CEF_CALLBACK record_key(cef_browser_host_t *host, const cef_keyboard_input_event_t *event)
{
    assert(host == web.host && event->size == sizeof *event);
    assert(input.key_count < sizeof input.keys / sizeof input.keys[0]);
    input.keys[input.key_count++] = *event;
}

static void CEF_CALLBACK record_mouse(cef_browser_host_t *host, const cef_mouse_input_event_t *event)
{
    assert(host == web.host && event->size == sizeof *event);
    input.mouse = *event;
    input.mouse_count++;
}

static void CEF_CALLBACK record_wheel(cef_browser_host_t *host, const cef_wheel_input_event_t *event)
{
    assert(host == web.host && event->size == sizeof *event);
    input.wheel = *event;
    input.wheel_count++;
}

static void CEF_CALLBACK record_text(cef_browser_host_t *host, const cef_string_t *text,
                                     const cef_range_t *replacement, int cursor_offset)
{
    assert(host == web.host && !replacement && cursor_offset == 0);
    const char16_t expected[] = {0x00e9, 0xd83d, 0xde42};
    assert(text->length == sizeof expected / sizeof expected[0]);
    assert(memcmp(text->str, expected, sizeof expected) == 0);
    input.text_count++;
}

static void CEF_CALLBACK record_focus(cef_browser_host_t *host, int focused)
{
    assert(host == web.host);
    input.focused = focused;
    input.focus_count++;
}

static void CEF_CALLBACK record_capture_lost(cef_browser_host_t *host)
{
    assert(host == web.host);
    input.capture_count++;
}

static void CEF_CALLBACK record_hidden(cef_browser_host_t *host, int hidden)
{
    assert(host == web.host);
    input.hidden = hidden;
}

static void CEF_CALLBACK record_frame_rate(cef_browser_host_t *host, int frame_rate)
{
    assert(host == web.host);
    input.frame_rate = frame_rate;
}

#define FEED(op, type, ...) do { \
    const n2t_##type message = {__VA_ARGS__}; \
    uint8_t payload[32]; \
    int length = n2t_encode_##type(payload, sizeof payload, &message); \
    assert(length > 0); \
    assert(receive((n2t_header){.opcode = N2T_OP_##op, .target_id = web.surface}, \
                   payload, (size_t)length) == 0); \
} while (0)

static void CEF_CALLBACK record_invalidate(cef_browser_host_t *host, cef_paint_element_type_t type)
{
    assert(host == web.host && type == PET_VIEW);
    input.invalidations++;
}

static void test_input(void)
{
    cef_browser_host_t host = {
        .send_keyboard_event = record_key,
        .send_mouse_event = record_mouse,
        .send_wheel_event = record_wheel,
        .ime_commit_text = record_text,
        .set_focus = record_focus,
        .send_capture_lost_event = record_capture_lost,
        .was_hidden = record_hidden,
        .invalidate = record_invalidate,
        .set_windowless_frame_rate = record_frame_rate,
    };
    web.surface = 42;
    web.frame.width = 800;
    web.frame.height = 600;
    FEED(TEXT_INPUT, text_input, {"a", 1});
    for (int hide = 0; hide < 2; ++hide) {
        if (hide) FEED(VISIBILITY_EVENT, visibility_event, 0);
        else FEED(FOCUS_EVENT, focus_event, 0);
        FEED(TEXT_INPUT, text_input, {"x", 1});
        FEED(KEY_EVENT, key_event, 40, 0, N2T_KEY_ACTION_PRESS);
        FEED(KEY_EVENT, key_event, 41, 0, N2T_KEY_ACTION_PRESS);
        assert(!web.url && !stopping && !web.prompt_error && !strcmp(web.prompt.value, hide ? "ab" : "a"));
        if (hide) FEED(VISIBILITY_EVENT, visibility_event, 1);
        else FEED(FOCUS_EVENT, focus_event, 1);
        FEED(TEXT_INPUT, text_input, {"b", 1});
    }
    assert(!strcmp(web.prompt.value, "abb"));
    web.prompt.value[0] = 0;
    FEED(FOCUS_EVENT, focus_event, 1);
    assert(web.focused && !input.focus_count);
    web.host = &host;
    apply_focus_state();
    assert(!input.hidden && input.frame_rate == 60);
    assert(input.focus_count == 1 && input.focused && input.capture_count == 0);

    FEED(SCROLL_EVENT, scroll_event, 0, 0, 0);
    FEED(SCROLL_EVENT, scroll_event, NAN, 1, 0);
    assert(input.wheel_count == 0 && !web.active_until);
    FEED(SCROLL_EVENT, scroll_event, 0, 1, 0);
    assert(input.wheel_count == 1 && input.wheel.x == 400 && input.wheel.y == 300);
    assert(input.wheel.screen_x == 400 && input.wheel.screen_y == 300);
    FEED(POINTER_EVENT, pointer_event, 12.5f, 4.25f, 1, N2T_POINTER_ACTION_PRESS,
         N2T_MODIFIER_SHIFT);
    assert(input.mouse_count == 1 && input.mouse.type == CEF_MOUSE_EVENT_DOWN);
    assert(input.mouse.button == CEF_MOUSE_BUTTON_LEFT && input.mouse.click_count == 1);
    assert(input.mouse.x == 12.5f && input.mouse.y == 4.25f);
    assert(input.mouse.modifiers == (CEF_EVENTFLAG_LEFT_MOUSE_BUTTON | CEF_EVENTFLAG_SHIFT_DOWN));
    FEED(POINTER_EVENT, pointer_event, NAN, 0, 0, N2T_POINTER_ACTION_MOVE, 0);
    assert(input.mouse_count == 1);

    int64_t start = monotonic_ms();
    web.active_until = start + 125;
    FEED(SCROLL_EVENT, scroll_event, 150, -0.5f, N2T_MODIFIER_ALT);
    assert(web.active_until >= start + 250);
    assert(input.wheel_count == 2 && input.wheel.x == 12.5f && input.wheel.y == 4.25f);
    assert(input.wheel.delta_x == 4000 && input.wheel.delta_y == -20);
    assert(input.wheel.wheel_ticks_x == 100 && input.wheel.wheel_ticks_y == -0.5f);
    assert(input.wheel.modifiers == (CEF_EVENTFLAG_LEFT_MOUSE_BUTTON | CEF_EVENTFLAG_ALT_DOWN));

    web.active_until = 0;
    start = monotonic_ms();
    FEED(KEY_EVENT, key_event, 0x70004, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_REPEAT);
    assert(web.active_until >= start + 250);
    FEED(KEY_EVENT, key_event, 0x70004, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_RELEASE);
    FEED(KEY_EVENT, key_event, 0x70006, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS);
    FEED(KEY_EVENT, key_event, 0x90001, 0, N2T_KEY_ACTION_PRESS);
    assert(input.key_count == 2);
    assert(input.keys[0].type == CEF_KEY_EVENT_RAWKEYDOWN);
    assert(input.keys[0].dom_code == 0x70004);
    assert(input.keys[0].dom_key == (CEF_DOM_KEY_UNICODE_FLAG | 'A'));
    assert(input.keys[0].windows_key_code == 'A' && input.keys[0].text[0] == 0);
    assert(input.keys[0].modifiers == (CEF_EVENTFLAG_SHIFT_DOWN |
                                     CEF_EVENTFLAG_LEFT_MOUSE_BUTTON | CEF_EVENTFLAG_IS_REPEAT));
    assert(input.keys[1].type == CEF_KEY_EVENT_KEYUP);
    assert(input.keys[1].modifiers == (CEF_EVENTFLAG_SHIFT_DOWN | CEF_EVENTFLAG_LEFT_MOUSE_BUTTON));
    FEED(KEY_EVENT, key_event, 0x28, 0, N2T_KEY_ACTION_PRESS);
    assert(input.key_count == 4);
    assert(input.keys[2].type == CEF_KEY_EVENT_RAWKEYDOWN && input.keys[2].dom_key == CEF_DOM_KEY_ENTER);
    assert(input.keys[3].type == CEF_KEY_EVENT_CHAR && input.keys[3].text[0] == '\r');

    FEED(TEXT_INPUT, text_input, {"\xc3\xa9\xf0\x9f\x99\x82", 6});
    assert(input.text_count == 1);
    FEED(POINTER_EVENT, pointer_event, 12.5f, 4.25f, 1, N2T_POINTER_ACTION_RELEASE, 0);
    assert(input.mouse_count == 2 && input.mouse.type == CEF_MOUSE_EVENT_UP);
    assert(input.mouse.button == CEF_MOUSE_BUTTON_LEFT && input.mouse.modifiers == 0);
    FEED(POINTER_EVENT, pointer_event, 12.5f, 4.25f, 3, N2T_POINTER_ACTION_PRESS, 0);
    assert(input.mouse_count == 3 && input.mouse.button == CEF_MOUSE_BUTTON_RIGHT);
    assert(input.mouse.modifiers == CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON);
    FEED(FOCUS_EVENT, focus_event, 0);
    assert(!input.hidden && input.frame_rate == web.bg_fps);
    assert(input.focus_count == 2 && !input.focused && input.capture_count == 1);
    FEED(POINTER_EVENT, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    assert(input.mouse_count == 4 && input.mouse.type == CEF_MOUSE_EVENT_LEAVE);
    assert(input.mouse.x == 12.5f && input.mouse.y == 4.25f && input.mouse.modifiers == 0);
    FEED(SCROLL_EVENT, scroll_event, 1, 1, 0);
    assert(input.wheel_count == 3 && input.wheel.x == 12.5f && input.wheel.y == 4.25f);

    FEED(VISIBILITY_EVENT, visibility_event, 0);
    assert(input.hidden && !input.focused && web.paused);
    FEED(VISIBILITY_EVENT, visibility_event, 1);
    assert(!input.hidden && input.frame_rate == 2 && input.invalidations == 1);
    web.sequence = 1;
    web.bg_fps = 0;
    apply_focus_state();
    assert(input.hidden);
    FEED(FOCUS_EVENT, focus_event, 1);
    assert(input.focused && !input.hidden && input.frame_rate == 60);

    const uint16_t usages[] = {0x06, 0x19, 0x1b, 0x49, 0x49, 0x4c};
    const uint16_t blocked[] = {N2T_MODIFIER_CTRL, N2T_MODIFIER_SUPER, N2T_MODIFIER_CTRL,
                                N2T_MODIFIER_CTRL, N2T_MODIFIER_SHIFT, N2T_MODIFIER_SHIFT};
    for (size_t i = 0; i < sizeof usages / sizeof usages[0]; i++) {
        input.key_count = 0;
        FEED(KEY_EVENT, key_event, usages[i], blocked[i], N2T_KEY_ACTION_PRESS);
        FEED(KEY_EVENT, key_event, usages[i], 0, N2T_KEY_ACTION_REPEAT);
        FEED(KEY_EVENT, key_event, usages[i], 0, N2T_KEY_ACTION_RELEASE);
        assert(!input.key_count);
        FEED(KEY_EVENT, key_event, 0x70000u | usages[i], 0, N2T_KEY_ACTION_PRESS);
        FEED(KEY_EVENT, key_event, usages[i], 0, N2T_KEY_ACTION_REPEAT);
        FEED(KEY_EVENT, key_event, usages[i], blocked[i], N2T_KEY_ACTION_REPEAT);
        FEED(KEY_EVENT, key_event, usages[i], blocked[i], N2T_KEY_ACTION_RELEASE);
        assert(input.key_count == 3 && input.keys[0].type == CEF_KEY_EVENT_RAWKEYDOWN);
        assert(input.keys[1].modifiers & CEF_EVENTFLAG_IS_REPEAT);
        assert(input.keys[2].type == CEF_KEY_EVENT_KEYUP &&
               input.keys[2].dom_code == input.keys[0].dom_code);
    }

    FEED(POINTER_EVENT, pointer_event, 12, 4, 1, N2T_POINTER_ACTION_PRESS, 0);
    assert(web.buttons);
    unsigned captures = input.capture_count, moves = input.mouse_count;
    FEED(VISIBILITY_EVENT, visibility_event, 0);
    assert(!web.buttons && input.capture_count == captures + 1);
    FEED(POINTER_EVENT, pointer_event, 12, 4, 1, N2T_POINTER_ACTION_PRESS, 0);
    FEED(SCROLL_EVENT, scroll_event, 1, 1, 0);
    assert(!web.buttons && input.mouse_count == moves && input.wheel_count == 3);
    FEED(VISIBILITY_EVENT, visibility_event, 1);
    FEED(POINTER_EVENT, pointer_event, 15, 5, 0, N2T_POINTER_ACTION_MOVE, 0);
    assert(input.mouse_count == moves + 1 && !input.mouse.modifiers);

    web.bg_fps = 2; /* Blur without pausing, then pause without blurring. */
    for (int hide = 0; hide < 2; hide++) {
        input.key_count = 0;
        FEED(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
        FEED(KEY_EVENT, key_event, 6, 0, N2T_KEY_ACTION_PRESS);
        if (hide)
            FEED(VISIBILITY_EVENT, visibility_event, 0);
        else
            FEED(FOCUS_EVENT, focus_event, 0);
        assert(web.paused == hide && web.blurred == !hide);
        assert(input.key_count == 3 && input.keys[2].type == CEF_KEY_EVENT_KEYUP &&
               input.keys[2].dom_code == 0x70006);
        FEED(KEY_EVENT, key_event, 6, 0, N2T_KEY_ACTION_PRESS);
        FEED(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_REPEAT);
        FEED(TEXT_INPUT, text_input, {"\xc3\xa9\xf0\x9f\x99\x82", 6});
        assert(input.key_count == 3 && input.text_count == 1);
        FEED(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_RELEASE);
        assert(input.key_count == 4 && input.keys[3].type == CEF_KEY_EVENT_KEYUP &&
               input.keys[3].dom_code == 0x70004);
        if (hide)
            FEED(VISIBILITY_EVENT, visibility_event, 1);
        else
            FEED(FOCUS_EVENT, focus_event, 1);
        assert(input.focused && !input.hidden);
        FEED(KEY_EVENT, key_event, 6, 0, N2T_KEY_ACTION_RELEASE);
        assert(input.key_count == 4);
    }
    web.host = NULL;
}

int main(void)
{
    test_initial_url();
    test_prompt_size();
    test_damage();
    test_scroll_damage();
    test_popup();
    test_input();
    puts("web URL, region and input tests passed");
    return 0;
}
