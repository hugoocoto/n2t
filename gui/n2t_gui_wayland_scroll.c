#include "n2t_gui_wayland_scroll.h"

#ifndef __EMSCRIPTEN__
#ifdef N2T_GUI_WAYLAND_SCROLL
#include <stdlib.h>
#include <string.h>
#include <wayland-client.h>

enum precision { CONTINUOUS, DISCRETE, VALUE120 };

typedef struct {
    float ticks;
    enum precision precision;
} scroll_axis;

typedef struct {
    scroll_axis x, y;
    uint16_t stops;
    bool finger, sourced;
} scroll_frame;

typedef struct seat {
    struct seat *next;
    uint32_t name;
    struct wl_seat *seat;
    struct wl_pointer *pointer;
    struct wl_callback *pending;
    bool focused, resolved;
    float x, y;
    uint16_t active;
    scroll_frame frame;
} seat;

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_surface *surface;
static seat *seats;
static SDL_WindowID window_id;
static Uint32 frame_type;
static SDL_AtomicInt fallback;

/* SDL combines mouse IDs, so every seat must use the same source of deltas. */
static void update_fallback(void)
{
    bool ready = false;
    for (seat *s = seats; s; s = s->next) {
        if (!s->resolved) {
            ready = false;
            break;
        }
        if (s->pointer) ready = true;
    }
    SDL_SetAtomicInt(&fallback, !ready);
}

/* Filter at enqueue time. By SDL_AppEvent the pointer may already have left. */
static bool SDLCALL filter(void *data, SDL_Event *event)
{
    (void)data;
    return event->type != SDL_EVENT_MOUSE_WHEEL || event->wheel.windowID != window_id ||
           event->wheel.which != 0 || SDL_GetAtomicInt(&fallback);
}

static void focus(seat *s, bool on)
{
    if (s->focused == on) return;
    s->focused = on;
    s->active = 0;
    s->frame = (scroll_frame){0};
}

static void motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)p; (void)time;
    seat *s = data;
    s->x = wl_fixed_to_double(x);
    s->y = wl_fixed_to_double(y);
}

static void enter(void *data, struct wl_pointer *p, uint32_t serial,
                  struct wl_surface *target, wl_fixed_t x, wl_fixed_t y)
{
    (void)serial;
    focus(data, target == surface);
    motion(data, p, 0, x, y);
}

static void leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *target)
{
    (void)p; (void)serial; (void)target;
    focus(data, false);
}

static void button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
                   uint32_t code, uint32_t state)
{
    (void)data; (void)p; (void)serial; (void)time; (void)code; (void)state;
}

static scroll_axis *axis(seat *s, uint32_t id)
{
    return id == WL_POINTER_AXIS_HORIZONTAL_SCROLL ? &s->frame.x : &s->frame.y;
}

/* Wayland pairs discrete/value120 events with continuous values for the same motion. */
static void add_ticks(scroll_axis *a, enum precision precision, float ticks)
{
    if (precision < a->precision) return;
    if (precision > a->precision) a->ticks = 0;
    a->precision = precision;
    a->ticks += ticks;
}

static void continuous(void *data, struct wl_pointer *p, uint32_t time, uint32_t id, wl_fixed_t v)
{
    (void)p; (void)time;
    add_ticks(axis(data, id), CONTINUOUS, wl_fixed_to_double(v) / 10.0);
}

static void discrete(void *data, struct wl_pointer *p, uint32_t id, int32_t ticks)
{
    (void)p;
    add_ticks(axis(data, id), DISCRETE, ticks);
}

static void value120(void *data, struct wl_pointer *p, uint32_t id, int32_t v)
{
    (void)p;
    add_ticks(axis(data, id), VALUE120, v / 120.0f);
}

static void direction(void *data, struct wl_pointer *p, uint32_t id, uint32_t dir)
{
    /* Axis values already include the compositor's scroll preference. */
    (void)data; (void)p; (void)id; (void)dir;
}

static void source(void *data, struct wl_pointer *p, uint32_t kind)
{
    (void)p;
    seat *s = data;
    s->frame.sourced = true;
    s->frame.finger = kind == WL_POINTER_AXIS_SOURCE_FINGER;
}

static void stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t id)
{
    (void)p; (void)time;
    seat *s = data;
    s->frame.stops |= id == WL_POINTER_AXIS_HORIZONTAL_SCROLL ? N2T_SCROLL_STOP_X : N2T_SCROLL_STOP_Y;
}

static void frame(void *data, struct wl_pointer *p)
{
    (void)p;
    seat *s = data;
    scroll_frame f = s->frame;
    s->frame = (scroll_frame){0};
    if (!s->focused || s->pending) return;
    /* SDL supplies motion during fallback, but cannot end a native gesture. */
    if (SDL_GetAtomicInt(&fallback)) f = (scroll_frame){.stops = f.stops & s->active};
    float dx = f.x.ticks, dy = -f.y.ticks;
    uint16_t flags = n2t_gui_wayland_scroll_flags(&s->active, f.sourced, f.finger, f.stops, dx, dy);
    if (!dx && !dy && !(flags & (N2T_SCROLL_STOP_X | N2T_SCROLL_STOP_Y))) return;
    /* Private type, wheel layout. Keep flags inline so flushed events own no memory. */
    SDL_Event event = {.wheel = {.type = frame_type, .windowID = window_id,
                                 .which = n2t_gui_map_mods(SDL_GetModState()) | flags,
                                 .x = dx, .y = dy, .mouse_x = s->x, .mouse_y = s->y}};
    SDL_PushEvent(&event);
}

static const struct wl_pointer_listener pointer_listener = {
    .enter = enter, .leave = leave, .motion = motion, .button = button, .axis = continuous,
    .frame = frame, .axis_source = source, .axis_stop = stop, .axis_discrete = discrete,
    .axis_value120 = value120, .axis_relative_direction = direction,
};

/* SDL can receive a complete wheel frame before our pointer receives enter.
 * Keep SDL fallback until the compositor has processed get_pointer. */
static void pointer_ready(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    seat *s = data;
    wl_callback_destroy(callback);
    s->pending = NULL;
    s->resolved = true;
    update_fallback();
}

static const struct wl_callback_listener ready_listener = {pointer_ready};

static void capabilities(void *data, struct wl_seat *proxy, uint32_t caps)
{
    seat *s = data;
    if (caps & WL_SEAT_CAPABILITY_POINTER) {
        if (s->pointer) return;
        s->resolved = false;
        update_fallback();
        s->pointer = wl_seat_get_pointer(proxy);
        if (!s->pointer) return;
        s->pending = wl_display_sync(display);
        if (!s->pending || wl_pointer_add_listener(s->pointer, &pointer_listener, s) ||
            wl_callback_add_listener(s->pending, &ready_listener, s)) {
            if (s->pending) wl_callback_destroy(s->pending);
            s->pending = NULL;
            wl_pointer_release(s->pointer);
            s->pointer = NULL;
        }
        return;
    }
    if (s->pointer) {
        if (s->active) {
            s->frame = (scroll_frame){.stops = s->active};
            frame(s, s->pointer);
        }
        if (s->pending) wl_callback_destroy(s->pending);
        s->pending = NULL;
        focus(s, false);
        wl_pointer_release(s->pointer);
        s->pointer = NULL;
    }
    s->resolved = true;
    update_fallback();
}

static void seat_name(void *data, struct wl_seat *proxy, const char *name)
{
    (void)data; (void)proxy; (void)name;
}

static const struct wl_seat_listener seat_listener = {capabilities, seat_name};

static void global(void *data, struct wl_registry *r, uint32_t name,
                   const char *interface, uint32_t version)
{
    (void)data;
    if (strcmp(interface, wl_seat_interface.name)) return;
    seat *s = calloc(1, sizeof *s);
    if (!s) {
        n2t_gui_wayland_scroll_quit();
        return;
    }
    s->name = name;
    s->next = seats;
    seats = s;
    update_fallback();
    /* Unsupported seats keep SDL fallback active until removal. */
    if (version < 5) return;
    s->seat = wl_registry_bind(r, name, &wl_seat_interface, SDL_min(version, 9u));
    if (s->seat) wl_seat_add_listener(s->seat, &seat_listener, s);
}

static void remove_global(void *data, struct wl_registry *r, uint32_t name)
{
    (void)data; (void)r;
    for (seat **link = &seats; *link; link = &(*link)->next) {
        seat *s = *link;
        if (s->name != name) continue;
        *link = s->next;
        capabilities(s, s->seat, 0);
        if (s->seat) wl_seat_release(s->seat);
        free(s);
        return;
    }
}

static const struct wl_registry_listener registry_listener = {global, remove_global};

void n2t_gui_wayland_scroll_init(SDL_Window *window)
{
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    surface = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    SDL_EventFilter existing;
    if (!display || !surface || SDL_GetEventFilter(&existing, NULL)) return;
    if (!frame_type) frame_type = SDL_RegisterEvents(1);
    if (!frame_type) return;
    registry = wl_display_get_registry(display);
    if (!registry) return;
    window_id = SDL_GetWindowID(window);
    update_fallback();
    SDL_SetEventFilter(filter, NULL);
    wl_registry_add_listener(registry, &registry_listener, NULL);
}

void n2t_gui_wayland_scroll_quit(void)
{
    if (!registry) return;
    SDL_EventFilter current;
    if (SDL_GetEventFilter(&current, NULL) && current == filter) SDL_SetEventFilter(NULL, NULL);
    while (seats) remove_global(NULL, registry, seats->name);
    wl_registry_destroy(registry);
    SDL_FlushEvent(frame_type);
    registry = NULL;
}

bool n2t_gui_wayland_scroll_event(const SDL_Event *event, float density, n2t_gui_mapped_event *out)
{
    if (!frame_type || event->type != frame_type) return false;
    *out = (n2t_gui_mapped_event){
        .opcode = N2T_OP_SCROLL_EVENT, .timestamp = event->wheel.timestamp,
        .scroll = {.dx = event->wheel.x, .dy = event->wheel.y, .modifiers = event->wheel.which},
        .scroll_x = event->wheel.mouse_x * density, .scroll_y = event->wheel.mouse_y * density,
    };
    return true;
}
#else
void n2t_gui_wayland_scroll_init(SDL_Window *window) { (void)window; }
void n2t_gui_wayland_scroll_quit(void) {}
bool n2t_gui_wayland_scroll_event(const SDL_Event *event, float density, n2t_gui_mapped_event *out)
{
    (void)event; (void)density; (void)out;
    return false;
}
#endif
#endif
