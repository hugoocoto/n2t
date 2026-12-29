#include "web_core.h"
#include "n2t_client.h"
#include "n2t_prompt.h"
#include "n2t_utf8.h"
/* The SDK's mapping function shares a name with the protocol message type. */
#define n2t_shm_attach(...) web_map_shm(__VA_ARGS__) __asm__("n2t_shm_attach")
#include "n2t_shm.h"
#undef n2t_shm_attach

#include "include/capi/cef_app_capi.h"
#include "include/capi/cef_client_capi.h"
#include "include/capi/cef_input_event_utils_capi.h"
#include "include/capi/cef_parser_capi.h"
#include "include/internal/cef_types_keyboard_codes.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef WEB_CEF_DIR
#define WEB_CEF_DIR "/usr/lib/cef"
#endif

enum { RASTER_FIELDS_BYTES = 26, SHM_ATTACH_BYTES = 34, RASTER_QUEUE_BYTES = 4 * 1024 * 1024 };

/* Block host clipboard shortcuts while pairing releases with forwarded presses. */
static const struct {
    uint16_t usage, blocked;
} clipboard_keys[] = {
    {0x06, N2T_MODIFIER_CTRL | N2T_MODIFIER_SUPER}, /* C */
    {0x19, N2T_MODIFIER_CTRL | N2T_MODIFIER_SUPER}, /* V */
    {0x1b, N2T_MODIFIER_CTRL | N2T_MODIFIER_SUPER}, /* X */
    {0x49, N2T_MODIFIER_CTRL | N2T_MODIFIER_SUPER | N2T_MODIFIER_SHIFT}, /* Insert */
    {0x4c, N2T_MODIFIER_SHIFT}, /* Delete */
};
enum { CLIPBOARD_KEYS = sizeof clipboard_keys / sizeof clipboard_keys[0] };

static struct {
    web_frame frame;
    n2t_prompt prompt;
    char *url;
    const char *prompt_error;
    bool redraw;
    n2t_client *client;
    cef_browser_t *browser;
    cef_browser_host_t *host;
    n2t_shm buffer;
    uint32_t session, surface, buttons;
    unsigned tile_pixels;
    uint64_t sequence;
    int64_t active_until;
    float x, y;
    int error, bg_fps;
    bool forwarded[CLIPBOARD_KEYS];
    bool use_shm, busy, closed, pointer_inside, focused, blurred, throttle, hidden, paused;
} web = {.buffer = {.fd = -1}, .tile_pixels = WEB_TILE * WEB_TILE, .bg_fps = 2, .throttle = true};

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal handler requires lock-free atomic_int");
static atomic_int stopping;

static void stop(int sig)
{
    (void)sig;
    stopping = 1;
}

/* Static handlers keep an application reference for the process lifetime.
 * Getter results and non-self ref-counted callback arguments transfer a ref. */
#define CEF_HANDLER(type, name, ...)                                             \
    static atomic_uint name##_refs = 1;                                         \
    static void CEF_CALLBACK name##_add(cef_base_ref_counted_t *base)             \
    { (void)base; atomic_fetch_add(&name##_refs, 1); }                            \
    static int CEF_CALLBACK name##_release(cef_base_ref_counted_t *base)         \
    { (void)base; return atomic_fetch_sub(&name##_refs, 1) == 1; }                \
    static int CEF_CALLBACK name##_one(cef_base_ref_counted_t *base)             \
    { (void)base; return atomic_load(&name##_refs) == 1; }                       \
    static int CEF_CALLBACK name##_any(cef_base_ref_counted_t *base)             \
    { (void)base; return atomic_load(&name##_refs) != 0; }                       \
    static type name = {                                                       \
        .base = {sizeof(type), name##_add, name##_release, name##_one, name##_any}, \
        __VA_ARGS__                                                            \
    }

#define RELEASE(obj) do { if (obj) (obj)->base.release(&(obj)->base); } while (0)
#define UNUSED __attribute__((unused))

static void CEF_CALLBACK view_rect(cef_render_handler_t *self UNUSED, cef_browser_t *browser,
                                  cef_rect_t *rect)
{
    *rect = (cef_rect_t){0, 0, web.frame.width, web.frame.height};
    RELEASE(browser);
}

static int CEF_CALLBACK screen_point(cef_render_handler_t *self UNUSED, cef_browser_t *browser,
                                     int x, int y, int *sx, int *sy)
{
    *sx = x;
    *sy = y;
    RELEASE(browser);
    return 1;
}

static int CEF_CALLBACK screen_info(cef_render_handler_t *self UNUSED, cef_browser_t *browser,
                                    cef_screen_info_t *info)
{
    info->device_scale_factor = 1;
    info->rect = info->available_rect = (cef_rect_t){0, 0, web.frame.width, web.frame.height};
    RELEASE(browser);
    return 1;
}

static void CEF_CALLBACK popup_show(cef_render_handler_t *self UNUSED, cef_browser_t *browser,
                                   int show)
{
    if (!show)
        web_set_popup(&web.frame, (web_rect){0});
    RELEASE(browser);
}

static void CEF_CALLBACK popup_size(cef_render_handler_t *self UNUSED, cef_browser_t *browser,
                                   const cef_rect_t *rect)
{
    web_set_popup(&web.frame, (web_rect){rect->x, rect->y, rect->width, rect->height});
    RELEASE(browser);
}

static void CEF_CALLBACK paint(cef_render_handler_t *self UNUSED, cef_browser_t *browser,
                               cef_paint_element_type_t type, size_t count,
                               const cef_rect_t *dirty, const void *pixels, int width, int height)
{
    if (type == PET_VIEW) {
        if (!count)
            web_paint_view(&web.frame, pixels, width, height, (web_rect){0, 0, width, height});
        for (size_t i = 0; i < count; i++)
            web_paint_view(&web.frame, pixels, width, height,
                           (web_rect){dirty[i].x, dirty[i].y, dirty[i].width, dirty[i].height});
    } else if (type == PET_POPUP && !web.error) {
        web.error = web_paint_popup(&web.frame, pixels, width, height);
    }
    RELEASE(browser);
}

static int CEF_CALLBACK before_popup(
    cef_life_span_handler_t *self UNUSED, cef_browser_t *browser, cef_frame_t *frame,
    int id UNUSED, const cef_string_t *url UNUSED, const cef_string_t *name UNUSED,
    cef_window_open_disposition_t disposition UNUSED, int gesture UNUSED,
    cef_popup_features_t const *features UNUSED, cef_window_info_t *window UNUSED,
    cef_client_t **client UNUSED, cef_browser_settings_t *settings UNUSED,
    cef_dictionary_value_t **extra UNUSED, int *access UNUSED)
{
    RELEASE(frame);
    RELEASE(browser);
    return 1;
}

static void CEF_CALLBACK before_close(cef_life_span_handler_t *self UNUSED, cef_browser_t *browser)
{
    RELEASE(web.host);
    web.host = NULL;
    RELEASE(web.browser);
    web.browser = NULL;
    web.closed = true;
    RELEASE(browser);
}

static int CEF_CALLBACK before_browse(cef_request_handler_t *self UNUSED, cef_browser_t *browser,
                                      cef_frame_t *frame, cef_request_t *request,
                                      int gesture UNUSED, int redirect UNUSED)
{
    cef_string_userfree_t url = request->get_url(request);
    cef_string_utf8_t utf8 = {0};
    bool allowed = false;
    if (url && cef_string_utf16_to_utf8(url->str, url->length, &utf8)) {
        allowed = web_http_url(utf8.str);
        if (!allowed && !frame->is_main(frame) && utf8.str)
            allowed = !strcmp(utf8.str, "about:blank") || !strcmp(utf8.str, "about:srcdoc") ||
                      !strncmp(utf8.str, "data:", 5) || !strncmp(utf8.str, "blob:", 5);
    }
    cef_string_utf8_clear(&utf8);
    if (url)
        cef_string_userfree_free(url);
    RELEASE(request);
    RELEASE(frame);
    RELEASE(browser);
    return !allowed;
}

static void CEF_CALLBACK context_menu(cef_context_menu_handler_t *self UNUSED,
                                      cef_browser_t *browser, cef_frame_t *frame,
                                      cef_context_menu_params_t *params, cef_menu_model_t *model)
{
    model->clear(model);
    RELEASE(model);
    RELEASE(params);
    RELEASE(frame);
    RELEASE(browser);
}

static int CEF_CALLBACK file_dialog(
    cef_dialog_handler_t *self UNUSED, cef_browser_t *browser, cef_file_dialog_mode_t mode UNUSED,
    const cef_string_t *title UNUSED, const cef_string_t *path UNUSED, cef_string_list_t filters UNUSED,
    cef_string_list_t extensions UNUSED, cef_string_list_t descriptions UNUSED,
    cef_file_dialog_callback_t *callback)
{
    callback->cancel(callback);
    RELEASE(callback);
    RELEASE(browser);
    return 1;
}

static int CEF_CALLBACK before_download(cef_download_handler_t *self UNUSED, cef_browser_t *browser,
                                         cef_download_item_t *item, const cef_string_t *name UNUSED,
                                         cef_before_download_callback_t *callback)
{
    RELEASE(callback);
    RELEASE(item);
    RELEASE(browser);
    return 1;
}

CEF_HANDLER(cef_render_handler_t, render, .get_view_rect = view_rect,
            .get_screen_point = screen_point, .get_screen_info = screen_info,
            .on_paint = paint, .on_popup_show = popup_show, .on_popup_size = popup_size);
CEF_HANDLER(cef_life_span_handler_t, lifespan, .on_before_close = before_close,
            .on_before_popup = before_popup);
CEF_HANDLER(cef_request_handler_t, request, .on_before_browse = before_browse);
CEF_HANDLER(cef_context_menu_handler_t, menu, .on_before_context_menu = context_menu);
CEF_HANDLER(cef_dialog_handler_t, dialog, .on_file_dialog = file_dialog);
CEF_HANDLER(cef_download_handler_t, download, .on_before_download = before_download);

#define GET_HANDLER(type, name)                                                 \
    static type *CEF_CALLBACK get_##name(cef_client_t *self UNUSED)               \
    { name.base.add_ref(&name.base); return &name; }

GET_HANDLER(cef_render_handler_t, render)
GET_HANDLER(cef_life_span_handler_t, lifespan)
GET_HANDLER(cef_request_handler_t, request)
GET_HANDLER(cef_context_menu_handler_t, menu)
GET_HANDLER(cef_dialog_handler_t, dialog)
GET_HANDLER(cef_download_handler_t, download)

CEF_HANDLER(cef_client_t, client, .get_render_handler = get_render,
            .get_life_span_handler = get_lifespan, .get_request_handler = get_request,
            .get_context_menu_handler = get_menu, .get_dialog_handler = get_dialog,
            .get_download_handler = get_download);

static uint32_t modifiers(uint16_t m)
{
    return ((m & N2T_MODIFIER_SHIFT) ? CEF_EVENTFLAG_SHIFT_DOWN : 0) |
           ((m & N2T_MODIFIER_CTRL) ? CEF_EVENTFLAG_CONTROL_DOWN : 0) |
           ((m & N2T_MODIFIER_ALT) ? CEF_EVENTFLAG_ALT_DOWN : 0) |
           ((m & N2T_MODIFIER_SUPER) ? CEF_EVENTFLAG_COMMAND_DOWN : 0);
}

/* n2t carries physical HID and committed text as separate events. Use US
 * logical key names for shortcuts when the sender supplies only a HID code. */
static uint32_t logical_key(uint16_t usage, bool shift)
{
    static const char normal[] = "1234567890", shifted[] = "!@#$%^&*()";
    static const char signs[] = " -=[]\\#;'`,./", upper[] = " _+{}|~:\"~<>?";
    static const uint32_t editing[] = {
        CEF_DOM_KEY_ENTER, CEF_DOM_KEY_ESCAPE, CEF_DOM_KEY_BACKSPACE, CEF_DOM_KEY_TAB
    };
    static const uint32_t navigation[] = {
        CEF_DOM_KEY_INSERT, CEF_DOM_KEY_HOME, CEF_DOM_KEY_PAGE_UP,
        CEF_DOM_KEY_DEL, CEF_DOM_KEY_END, CEF_DOM_KEY_PAGE_DOWN, CEF_DOM_KEY_ARROW_RIGHT,
        CEF_DOM_KEY_ARROW_LEFT, CEF_DOM_KEY_ARROW_DOWN, CEF_DOM_KEY_ARROW_UP
    };
    static const uint32_t modifier[] = {
        CEF_DOM_KEY_CONTROL, CEF_DOM_KEY_SHIFT, CEF_DOM_KEY_ALT, CEF_DOM_KEY_META
    };
    if (usage >= 4 && usage <= 0x1d)
        return CEF_DOM_KEY_UNICODE_FLAG | ((shift ? 'A' : 'a') + usage - 4);
    if (usage >= 0x1e && usage <= 0x27)
        return CEF_DOM_KEY_UNICODE_FLAG | (shift ? shifted : normal)[usage - 0x1e];
    if (usage >= 0x28 && usage <= 0x2b)
        return editing[usage - 0x28];
    if (usage >= 0x2c && usage <= 0x38)
        return CEF_DOM_KEY_UNICODE_FLAG | (shift ? upper : signs)[usage - 0x2c];
    if (usage >= 0x3a && usage <= 0x45)
        return CEF_DOM_KEY_F1 + usage - 0x3a;
    if (usage >= 0x49 && usage <= 0x52)
        return navigation[usage - 0x49];
    if (usage >= 0xe0 && usage <= 0xe7)
        return modifier[(usage - 0xe0) % 4];
    if (usage == 0x58)
        return CEF_DOM_KEY_ENTER;
    return CEF_DOM_KEY_NONE;
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void key_event(n2t_key_event m)
{
    unsigned page = m.hid_usage >> 16;
    uint16_t usage = (uint16_t)m.hid_usage;
    if ((page && page != 7) || !usage)
        return;
    unsigned i = 0;
    while (i < CLIPBOARD_KEYS && clipboard_keys[i].usage != usage)
        i++;
    if (i < CLIPBOARD_KEYS) {
        if (m.action != N2T_KEY_ACTION_PRESS && !web.forwarded[i])
            return;
        if (m.action != N2T_KEY_ACTION_RELEASE && (m.modifiers & clipboard_keys[i].blocked))
            return;
    }
    uint32_t code = 0x70000u | usage;
    uint32_t key = logical_key(usage, m.modifiers & N2T_MODIFIER_SHIFT);
    int vk = cef_windows_key_code_from_dom_code_and_key(code, key);
    if (!vk)
        return;
    cef_keyboard_input_event_t event = {
        .size = sizeof event,
        .type = m.action == N2T_KEY_ACTION_RELEASE ? CEF_KEY_EVENT_KEYUP : CEF_KEY_EVENT_RAWKEYDOWN,
        .modifiers = modifiers(m.modifiers) | web.buttons,
        .dom_code = code, .dom_key = key, .windows_key_code = vk
    };
    if (m.action == N2T_KEY_ACTION_REPEAT)
        event.modifiers |= CEF_EVENTFLAG_IS_REPEAT;
    if (usage >= 0xe0 && usage <= 0xe7)
        event.modifiers |= usage < 0xe4 ? CEF_EVENTFLAG_IS_LEFT : CEF_EVENTFLAG_IS_RIGHT;
    if (usage >= 0x54 && usage <= 0x63)
        event.modifiers |= CEF_EVENTFLAG_IS_KEY_PAD;
    web.active_until = monotonic_ms() + 250;
    web.host->send_keyboard_event(web.host, &event);
    if (i < CLIPBOARD_KEYS)
        web.forwarded[i] = m.action != N2T_KEY_ACTION_RELEASE;
    if (key == CEF_DOM_KEY_ENTER && m.action != N2T_KEY_ACTION_RELEASE &&
        !(m.modifiers & (N2T_MODIFIER_CTRL | N2T_MODIFIER_ALT | N2T_MODIFIER_SUPER))) {
        event.type = CEF_KEY_EVENT_CHAR;
        event.text[0] = event.unmodified_text[0] = '\r';
        web.host->send_keyboard_event(web.host, &event);
    }
}

static void pointer_event(n2t_pointer_event m)
{
    static const uint32_t flags[] = {
        0, CEF_EVENTFLAG_LEFT_MOUSE_BUTTON, CEF_EVENTFLAG_MIDDLE_MOUSE_BUTTON,
        CEF_EVENTFLAG_RIGHT_MOUSE_BUTTON
    };
    static const cef_mouse_input_event_type_t types[] = {
        CEF_MOUSE_EVENT_MOVE, CEF_MOUSE_EVENT_DOWN, CEF_MOUSE_EVENT_UP,
        CEF_MOUSE_EVENT_ENTER, CEF_MOUSE_EVENT_LEAVE
    };
    if (m.action > N2T_POINTER_ACTION_LEAVE)
        return;
    bool click = m.action == N2T_POINTER_ACTION_PRESS || m.action == N2T_POINTER_ACTION_RELEASE;
    if (click && (!m.button || m.button > 3))
        return;

    /* GUI enter/leave events may carry no position. */
    if (m.action != N2T_POINTER_ACTION_ENTER && m.action != N2T_POINTER_ACTION_LEAVE) {
        if (!isfinite(m.x) || !isfinite(m.y))
            return;
        web.x = m.x;
        web.y = m.y;
    }
    web.pointer_inside = m.action != N2T_POINTER_ACTION_LEAVE;
    if (!web.host)
        return;
    if (click) {
        if (m.action == N2T_POINTER_ACTION_PRESS)
            web.buttons |= flags[m.button];
        else
            web.buttons &= ~flags[m.button];
    }
    cef_mouse_input_event_t event = {
        .size = sizeof event, .type = types[m.action],
        .x = web.x, .y = web.y, .screen_x = web.x, .screen_y = web.y,
        .button = click ? (cef_mouse_button_type_t)(m.button - 1) : CEF_MOUSE_BUTTON_NONE,
        .click_count = click ? 1 : 0, .modifiers = modifiers(m.modifiers) | web.buttons,
        .pointer_type = CEF_POINTER_TYPE_MOUSE, .pointer_id = INT32_MAX, .device_id = -1
    };
    web.active_until = monotonic_ms() + 250;
    web.host->send_mouse_event(web.host, &event);
}

static void scroll_event(n2t_scroll_event m)
{
    if (!isfinite(m.dx) || !isfinite(m.dy) || (m.dx == 0 && m.dy == 0))
        return;
    float dx = fmaxf(-100, fminf(100, m.dx)), dy = fmaxf(-100, fminf(100, m.dy));
    bool center = !web.pointer_inside && web.x == 0 && web.y == 0;
    float x = center ? web.frame.width / 2 : web.x;
    float y = center ? web.frame.height / 2 : web.y;
    cef_wheel_input_event_t event = {
        .size = sizeof event, .x = x, .y = y, .screen_x = x, .screen_y = y,
        .modifiers = modifiers(m.modifiers) | web.buttons,
        .delta_x = 40 * dx, .delta_y = 40 * dy, .wheel_ticks_x = dx, .wheel_ticks_y = dy
    };
    web.active_until = monotonic_ms() + 250;
    web.host->send_wheel_event(web.host, &event);
}

static int resize(uint32_t w, uint32_t h)
{
    if (w == (uint32_t)web.frame.width && h == (uint32_t)web.frame.height)
        return 0;
    if (!web.url)
        web.redraw = true;
    int rc = web_frame_resize(&web.frame, w, h);
    if (!rc && web.host)
        web.host->was_resized(web.host);
    return rc;
}

#define DECODE(type)                                                            \
    n2t_##type m;                                                               \
    if (n2t_decode_##type(&m, payload, len) != (int)len) return -EPROTO

static int create_surface(void)
{
    return n2t_client_surface_create(web.client, web.session, web.frame.width, web.frame.height, 1);
}

static char *initial_url(const char *address);

static bool set_cef_string(cef_string_t *out, const char *s)
{
    return cef_string_utf8_to_utf16(s, strlen(s), out) != 0;
}

static bool valid_prompt_url(const char *url)
{
    cef_urlparts_t parts = {.size = sizeof parts};
    cef_string_t parsed = {0};
    bool valid = set_cef_string(&parts.spec, url) && cef_create_url(&parts, &parsed);
    cef_string_clear(&parts.spec);
    cef_string_clear(&parsed);
    return valid;
}

static void apply_focus_state(void)
{
    bool paused = web.throttle && (web.hidden || (web.host && !web.focused && !web.bg_fps && web.sequence));
    if (!web.host) {
        web.paused = paused;
        return;
    }
    if (paused && !web.paused) {
        if (web.buttons) web.host->send_capture_lost_event(web.host);
        web.buttons = 0;
        web.pointer_inside = false;
    }
    bool resume = web.paused && !paused;
    if (!web.focused || paused) {
        for (unsigned i = 0; i < CLIPBOARD_KEYS; i++)
            if (web.forwarded[i])
                key_event((n2t_key_event){clipboard_keys[i].usage, 0, N2T_KEY_ACTION_RELEASE});
    }
    web.paused = paused;
    web.host->was_hidden(web.host, paused);
    if (!paused) {
        int fps = web.focused || !web.throttle || !web.bg_fps ? 60 : web.bg_fps;
        web.host->set_windowless_frame_rate(web.host, fps);
        if (resume) {
            web.frame.painted = false;
            web.host->invalidate(web.host, PET_VIEW);
        }
    }
    web.host->set_focus(web.host, web.focused && !paused);
}

static int receive(n2t_header h, const uint8_t *payload, size_t len)
{
    switch (h.opcode) {
    case N2T_OP_ERROR: {
        DECODE(error);
        fprintf(stderr, "n2t-web: server rejected %s (%d)\n", n2t_opcode_name(m.failed_opcode),
                m.code);
        return -EPROTO;
    }
    case N2T_OP_SESSION_CREATE: {
        DECODE(session_create);
        if (web.session || !m.session_id)
            return -EPROTO;
        web.session = m.session_id;
        return create_surface();
    }
    case N2T_OP_SURFACE_CREATE: {
        DECODE(surface_create);
        if (web.surface || !web.session || h.target_id != web.session || !m.surface_id)
            return -EPROTO;
        web.surface = m.surface_id;
        web.redraw = !web.url;
        int rc = resize(m.width, m.height);
        return rc ? rc : n2t_client_surface_title(web.client, web.surface, "n2t-web");
    }
    default:
        break;
    }
    if (h.opcode == N2T_OP_VISIBILITY_EVENT) {
        DECODE(visibility_event);
        if (!web.surface || h.target_id != web.surface || m.visible > 1)
            return -EPROTO;
        web.hidden = !m.visible;
        apply_focus_state();
        return 0;
    }
    if (!web.surface || h.target_id != web.surface)
        return 0;
    if (!web.url && !web.host && !web.blurred && !web.paused) {
        int action = n2t_prompt_event(&web.prompt, h, payload, len);
        if (action < 0)
            return action;
        if (action == N2T_PROMPT_CANCEL) {
            stopping = 1;
            return 0;
        }
        if (action == N2T_PROMPT_SUBMIT) {
            web.url = initial_url(web.prompt.value);
            if (web.url && !valid_prompt_url(web.url)) {
                free(web.url);
                web.url = NULL;
            }
            web.prompt_error = web.url ? NULL : "Enter a host or an HTTP or HTTPS URL";
        } else if (action == N2T_PROMPT_REDRAW) {
            web.prompt_error = NULL;
        }
        if (action) {
            web.redraw = true;
            return 0;
        }
    }
    switch (h.opcode) {
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        return resize(m.width, m.height);
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event);
        return resize(m.width, m.height);
    }
    case N2T_OP_SURFACE_DESTROY:
        web.surface = 0;
        stopping = 1;
        break;
    case N2T_OP_SHM_RELEASE: {
        DECODE(shm_release);
        if (m.buffer_id == 1)
            web.busy = false;
        break;
    }
    case N2T_OP_KEY_EVENT: {
        DECODE(key_event);
        if (web.host && m.action <= N2T_KEY_ACTION_REPEAT &&
            (m.action == N2T_KEY_ACTION_RELEASE || (!web.paused && !web.blurred)))
            key_event(m);
        break;
    }
    case N2T_OP_TEXT_INPUT: {
        DECODE(text_input);
        cef_string_t text = {0};
        if (web.host && !web.paused && !web.blurred && m.text.len &&
            cef_string_utf8_to_utf16(m.text.data, m.text.len, &text))
            web.host->ime_commit_text(web.host, &text, NULL, 0);
        cef_string_clear(&text);
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event);
        if (!web.paused) pointer_event(m);
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event);
        if (web.host && !web.paused)
            scroll_event(m);
        break;
    }
    case N2T_OP_FOCUS_EVENT: {
        DECODE(focus_event);
        web.focused = m.focused != 0;
        web.blurred = !web.focused;
        if (web.host && !web.focused) {
            web.buttons = 0;
            web.host->send_capture_lost_event(web.host);
        }
        apply_focus_state();
        break;
    }
    default:
        break;
    }
    return 0;
}

static int send_tile(web_rect tile, size_t *queued)
{
    uint8_t pixels[64 * 1024];
    unsigned limit = sizeof pixels / 4;
    if (limit > web.tile_pixels)
        limit = web.tile_pixels;
    int right = tile.x + tile.w, bottom = tile.y + tile.h;
    for (int x = tile.x; x < right;) {
        int w = right - x;
        if ((unsigned)w > limit)
            w = (int)limit;
        int rows = (int)(limit / (unsigned)w);
        for (int y = tile.y; y < bottom;) {
            int h = bottom - y < rows ? bottom - y : rows;
            if (*queued >= RASTER_QUEUE_BYTES) {
                int rc = n2t_client_flush(web.client, 1000);
                if (rc)
                    return rc == -EAGAIN ? -ETIMEDOUT : rc;
                *queued = 0;
            }
            unsigned pitch = (unsigned)w * 4;
            web_copy_tile(&web.frame, (web_rect){x, y, w, h}, pixels, pitch);
            n2t_raster_tile raster = {x, y, w, h, N2T_PIXEL_FORMAT_BGRA8,
                                      pitch, {pixels, pitch * h}};
            int rc = n2t_client_send_raster_tile(web.client, web.surface, &raster,
                                                N2T_FLAG_COMPRESSED_LZ4);
            if (rc)
                return rc;
            *queued += raster.pixels.len + 64;
            y += h;
        }
        x += w;
    }
    return 0;
}

static int present(void)
{
    if (web.paused || web.busy || n2t_client_want_write(web.client))
        return 0;
    unsigned cursor = 0;
    web_rect tile;
    if (!web_next_region(&web.frame, &cursor, &tile))
        return 0;

    uint64_t sequence = web.sequence + 1;
    size_t stride = (size_t)web.frame.width * 4;
    size_t size = stride * web.frame.height;
    if (web.use_shm) {
        if (web.buffer.size != size) {
            n2t_shm_destroy(&web.buffer);
            int rc = n2t_shm_create(size, &web.buffer);
            if (rc)
                return rc;
        }
        n2t_shm_attach attach = {1, 0, size, web.frame.width, web.frame.height, stride,
                                 N2T_PIXEL_FORMAT_BGRA8};
        int rc = n2t_client_send_shm_attach(web.client, web.surface, &attach, web.buffer.fd);
        if (rc)
            return rc;
    }

    size_t queued = 0;
    do {
        int rc;
        if (web.use_shm) {
            uint8_t *dst = (uint8_t *)web.buffer.data + tile.y * stride + tile.x * 4;
            web_copy_tile(&web.frame, tile, dst, stride);
            n2t_shm_damage damage = {1, tile.x, tile.y, tile.w, tile.h, sequence};
            rc = n2t_client_send_shm_damage(web.client, web.surface, &damage);
        } else {
            rc = send_tile(tile, &queued);
        }
        if (rc)
            return rc;
    } while (web_next_region(&web.frame, &cursor, &tile));

    int rc = n2t_client_frame_commit(web.client, web.surface, sequence);
    if (!rc) {
        web.sequence = sequence;
        if (web.focused) web.active_until = monotonic_ms() + 250;
        web.busy = web.use_shm;
        web_clear_damage(&web.frame);
        if (sequence == 1 && !web.bg_fps)
            apply_focus_state();
    }
    return rc;
}

static int pump(int timeout)
{
    int rc = n2t_client_step(web.client, timeout);
    for (unsigned i = 0; rc > 0 && i < 128 && !stopping; i++) {
        n2t_header h;
        const uint8_t *payload;
        size_t len;
        int fd;
        rc = n2t_client_poll_frame(web.client, &h, &payload, &len, &fd);
        if (fd >= 0)
            close(fd);
        if (rc <= 0)
            break;
        rc = receive(h, payload, len);
        if (rc)
            return rc;
        rc = 1;
    }
    return rc < 0 ? rc : 0;
}

static int connect_server(const char *uri, bool allow_shm)
{
    web.client = uri ? n2t_client_connect_uri(uri, NULL) : n2t_client_connect_unix(NULL);
    if (!web.client)
        return -errno;
    uint64_t caps = N2T_CAP_VISIBILITY | N2T_CAP_RASTER_TILE | N2T_CAP_LZ4 | (allow_shm ? N2T_CAP_SHM : 0);
    if (!web.url)
        caps |= N2T_CAP_DRAW_LIST;
    int rc = n2t_client_handshake(web.client, N2T_CLIENT_ROLE_PLUGIN, caps, "n2t-web");
    if (rc)
        return rc;
    const n2t_client_info *info = n2t_client_get_info(web.client);
    if (!web.url && !(info->caps & N2T_CAP_DRAW_LIST))
        return -ENOTSUP;
    web.use_shm = allow_shm && (info->caps & N2T_CAP_SHM) &&
                  info->max_payload_len >= SHM_ATTACH_BYTES;
    if (!web.use_shm) {
        if (!(info->caps & N2T_CAP_RASTER_TILE))
            return -ENOTSUP;
        if (info->max_payload_len < RASTER_FIELDS_BYTES + 4)
            return -EMSGSIZE;
        web.tile_pixels = (info->max_payload_len - RASTER_FIELDS_BYTES) / 4;
    }
    if (!web.session)
        return n2t_client_session_create(web.client, "n2t-web");
    rc = n2t_client_session_attach(web.client, web.session, false);
    return rc ? rc : create_surface();
}

static int draw_prompt(n2t_draw_builder *draw, size_t limit)
{
    int w = web.frame.width, h = web.frame.height;
    int rc = n2t_prompt_draw(&web.prompt, draw, w, h, "URL", web.prompt_error);
    if (rc || draw->buf.len <= limit)
        return rc;

    /* Measure the compact prompt with the last grapheme, then fit a longer suffix. */
    const char *value = web.prompt.value;
    size_t len = strlen(value), last = n2t_utf8_prev(value, len);
    n2t_prompt display = {0};
    memcpy(display.value, value + last, len - last + 1);
    rc = n2t_prompt_draw(&display, draw, w, h, NULL, web.prompt_error);
    if (rc || draw->buf.len > limit)
        return rc ? rc : -EMSGSIZE;
    size_t start = 0;
    while (last - start > limit - draw->buf.len)
        start += n2t_utf8_next(value + start, len - start, NULL);
    if (start == last)
        return 0;
    memcpy(display.value, value + start, len - start + 1);
    return n2t_prompt_draw(&display, draw, w, h, NULL, web.prompt_error);
}

static int await_url(void)
{
    n2t_draw_builder draw;
    int rc = n2t_draw_builder_init(&draw);
    while (!rc && !stopping && !web.url) {
        rc = pump(100);
        if (rc || stopping || !web.surface || !web.redraw)
            continue;
        web.redraw = false;
        n2t_draw_builder_reset(&draw);
        /* An empty list clears the retained prompt on the first browser commit. */
        if (!web.url)
            rc = draw_prompt(&draw, n2t_client_get_info(web.client)->max_payload_len);
        if (!rc)
            rc = n2t_client_send_draw_list(web.client, web.surface, &draw);
        if (!rc && !web.url)
            rc = n2t_client_frame_commit(web.client, web.surface, ++web.sequence);
    }
    n2t_draw_builder_free(&draw);
    return rc;
}

static int run(const char *uri, bool allow_shm)
{
    int rc = web.client ? 0 : connect_server(uri, allow_shm);
    while (!rc && !stopping && !web.surface) {
        cef_do_message_loop_work();
        rc = pump(10);
    }

    if (!rc && !stopping) {
        cef_string_t initial = {0};
        cef_window_info_t window = {.size = sizeof window, .windowless_rendering_enabled = 1};
        cef_browser_settings_t settings = {
            .size = sizeof settings, .windowless_frame_rate = 60, .background_color = 0xffffffffu,
            .javascript_access_clipboard = STATE_DISABLED, .javascript_dom_paste = STATE_DISABLED
        };
        if (!set_cef_string(&initial, web.url))
            rc = -EINVAL;
        else {
            client.base.add_ref(&client.base);
            web.browser = cef_browser_host_create_browser_sync(&window, &client, &initial,
                                                              &settings, NULL, NULL);
            if (web.browser) {
                web.host = web.browser->get_host(web.browser);
                apply_focus_state();
            } else {
                rc = -EIO;
            }
        }
        cef_string_clear(&initial);
    }

    while (!rc && !stopping && !web.closed) {
        /* Poll faster during input and active foreground animation. */
        rc = pump(monotonic_ms() < web.active_until ? 2 : 10);
        if (rc || stopping)
            break;
        cef_do_message_loop_work();
        rc = web.error;
        if (!rc && !web.closed)
            rc = present();
    }

    if (web.host) {
        cef_browser_host_t *host = web.host;
        host->base.add_ref(&host->base);
        host->close_browser(host, 1);
        RELEASE(host);
        while (!web.closed) {
            cef_do_message_loop_work();
            usleep(1000);
        }
    }

    return rc;
}

static const char usage[] =
    "Usage: n2t-web [--connect unix:///path|ssh://host] [--session ID] [--no-shm] "
    "[--background-fps N] [--no-throttle] [URL]\n";

static uint32_t session_id(const char *s)
{
    if (*s < '0' || *s > '9')
        return 0;
    char *end;
    errno = 0;
    unsigned long id = strtoul(s, &end, 10);
    return errno || *end || id > UINT32_MAX ? 0 : (uint32_t)id;
}

static bool cache_path(char *path, size_t size)
{
    const char *override = getenv("N2T_WEB_CACHE_DIR");
    const char *cache = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    int n = -1;
    if (override)
        n = snprintf(path, size, "%s", override);
    else if (cache && *cache == '/')
        n = snprintf(path, size, "%s/n2t-web", cache);
    else if (home && *home == '/')
        n = snprintf(path, size, "%s/.cache/n2t-web", home);
    if (n <= 1 || (size_t)n >= size || path[0] != '/')
        return false;
    /* CEF allows only one browser process per profile root. */
    if (web.session) {
        int len = snprintf(path + n, size - n, "/session-%u", web.session);
        return len > 0 && (size_t)len < size - n;
    }
    return true;
}

static char *initial_url(const char *address)
{
    if (web_http_url(address))
        return strdup(address);

    /* Only a numeric port may follow a bare host. Ignore colons in the path. */
    const char *end = address + strcspn(address, "/?#");
    if (end == address || *address == '-' || memchr(address, '@', end - address) ||
        memchr(address, '\\', end - address))
        return NULL;
    const char *host_end = address + strcspn(address, ":/?#");
    if (*address == '[') {
        const char *close = memchr(address, ']', end - address);
        if (!close || close == address + 1)
            return NULL;
        host_end = close + 1;
    }
    if (host_end == address)
        return NULL;
    if (host_end < end) {
        const char *port = host_end + 1;
        if (*host_end != ':' || port == end || port + strspn(port, "0123456789") != end)
            return NULL;
    }

    size_t size = sizeof "https://" + strlen(address);
    char *url = malloc(size);
    if (!url)
        return NULL;
    snprintf(url, size, "https://%s", address);
    if (!web_http_url(url)) {
        free(url);
        return NULL;
    }
    return url;
}

static int start_browser(char *program, const char *uri, bool shm);

int main(int argc, char **argv)
{
    const char *hash = cef_api_hash(CEF_API_VERSION, 0);
    if (!hash || strcmp(hash, CEF_API_HASH_PLATFORM)) {
        fputs("n2t-web: CEF header/library API mismatch\n", stderr);
        return 1;
    }
    cef_main_args_t args = {.argc = argc, .argv = argv};
    int subprocess = cef_execute_process(&args, NULL, NULL);
    /* Chromium can reset the stack guard after fork, invalidating main's saved guard. */
    if (subprocess >= 0)
        exit(subprocess);

    const char *uri = NULL, *address = NULL;
    bool shm = true;
    const char *background = getenv("N2T_BACKGROUND_FPS");
    if (background && *background) {
        if (!strcmp(background, "false") || !strcmp(background, "off"))
            web.throttle = false;
        else if (!background[strspn(background, "0123456789")] && strtoul(background, NULL, 10) <= 60)
            web.bg_fps = atoi(background);
    }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help")) {
            fputs(usage, stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--no-shm")) {
            shm = false;
        } else if (!strcmp(argv[i], "--no-throttle")) {
            web.throttle = false;
        } else if (!strcmp(argv[i], "--background-fps") && i + 1 < argc) {
            char *end;
            const char *v = argv[++i];
            unsigned long long n = strtoull(v, &end, 10);
            if (n > 60 || *end || *v < '0' || *v > '9') {
                fputs(usage, stderr);
                return 2;
            }
            web.throttle = true;
            web.bg_fps = (int)n;
        } else if (!strcmp(argv[i], "--connect") && !uri && i + 1 < argc) {
            uri = argv[++i];
        } else if (!strcmp(argv[i], "--session") && !web.session && i + 1 < argc) {
            web.session = session_id(argv[++i]);
            if (!web.session) {
                fputs(usage, stderr);
                return 2;
            }
        } else if (!address && argv[i][0] != '-') {
            address = argv[i];
        } else {
            fputs(usage, stderr);
            return 2;
        }
    }
    if (uri && strncmp(uri, "unix://", 7) && strncmp(uri, "ssh://", 6)) {
        fputs(usage, stderr);
        return 2;
    }
    if (address && !(web.url = initial_url(address))) {
        fputs(usage, stderr);
        return 2;
    }
    int rc = start_browser(argv[0], uri, shm);
    free(web.url);
    n2t_client_destroy(web.client);
    n2t_shm_destroy(&web.buffer);
    web_frame_free(&web.frame);
    return rc;
}

static int start_browser(char *program, const char *uri, bool shm)
{
    if (geteuid() == 0) {
        fputs("n2t-web: run the sandboxed viewer as a non-root user\n", stderr);
        return 1;
    }

    char profile[PATH_MAX];
    if (!cache_path(profile, sizeof profile)) {
        fputs("n2t-web: set N2T_WEB_CACHE_DIR to an absolute profile directory\n", stderr);
        return 1;
    }
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    int rc = web_frame_resize(&web.frame, 960, 640);
    if (!rc && !web.url) {
        rc = connect_server(uri, shm);
        if (!rc)
            rc = await_url();
    }
    if (rc || stopping)
        goto done;

    cef_settings_t settings = {
        .size = sizeof settings, .command_line_args_disabled = 1,
        .windowless_rendering_enabled = 1, .background_color = 0xffffffffu
    };
    if (!set_cef_string(&settings.root_cache_path, profile) ||
        !set_cef_string(&settings.resources_dir_path, WEB_CEF_DIR) ||
        !set_cef_string(&settings.locales_dir_path, WEB_CEF_DIR "/locales"))
        return 1;

    char *browser_argv[] = {program, NULL};
    cef_main_args_t args = {.argc = 1, .argv = browser_argv};
    if (!cef_initialize(&args, &settings, NULL, NULL)) {
        int code = cef_get_exit_code();
        fprintf(stderr, "n2t-web: CEF initialization ended (%d)\n", code);
        return code ? code : 1;
    }
    cef_string_clear(&settings.root_cache_path);
    cef_string_clear(&settings.resources_dir_path);
    cef_string_clear(&settings.locales_dir_path);

    rc = run(uri, shm);
    cef_shutdown();

done:
    if (!rc && web.surface) {
        rc = n2t_client_surface_destroy(web.client, web.surface);
        if (!rc)
            rc = n2t_client_flush(web.client, 1000);
    }
    if (rc)
        fprintf(stderr, "n2t-web: %s\n", strerror(-rc));
    return rc != 0;
}
