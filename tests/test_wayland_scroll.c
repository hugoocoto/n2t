#define N2T_GUI_WAYLAND_SCROLL
#include "../gui/n2t_gui_wayland_scroll.c"
#include <assert.h>
#include <sys/socket.h>
#include <unistd.h>

static seat *add_pointer_seat(uint32_t name)
{
    global(NULL, registry, name, wl_seat_interface.name, 5);
    seat *s = seats;
    assert(s && s->name == name && s->seat);
    capabilities(s, s->seat, WL_SEAT_CAPABILITY_POINTER);
    assert(s->pointer && s->pending);
    focus(s, true);
    return s;
}

static void expect_scroll_source(seat *s, bool use_sdl)
{
    SDL_Event e = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .windowID = window_id, .y = -1}};
    assert(SDL_PushEvent(&e) == use_sdl);
    continuous(s, s->pointer, 0, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(10));
    frame(s, s->pointer);

    Uint32 expected = use_sdl ? SDL_EVENT_MOUSE_WHEEL : frame_type;
    Uint32 suppressed = use_sdl ? frame_type : SDL_EVENT_MOUSE_WHEEL;
    assert(SDL_PeepEvents(&e, 1, SDL_GETEVENT, expected, expected) == 1);
    assert(e.wheel.x == 0 && e.wheel.y == -1);
    assert(SDL_PeepEvents(&e, 1, SDL_GETEVENT, suppressed, suppressed) == 0);
}

static void test_multi_seat_fallback(void)
{
    /* Real client proxies with registry, capability and readiness events driven directly. */
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    display = wl_display_connect_to_fd(pair[0]);
    assert(display);
    registry = wl_display_get_registry(display);
    assert(registry);
    window_id = 1;
    SDL_SetEventFilter(filter, NULL);

    seat *first = add_pointer_seat(1);
    pointer_ready(first, first->pending, 0);
    source(first, first->pointer, WL_POINTER_AXIS_SOURCE_FINGER);
    expect_scroll_source(first, false);

    seat *second = add_pointer_seat(2);
    expect_scroll_source(first, true);
    expect_scroll_source(second, true);

    continuous(first, first->pointer, 0, WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_int(10));
    stop(first, first->pointer, 0, WL_POINTER_AXIS_VERTICAL_SCROLL);
    frame(first, first->pointer);
    SDL_Event e;
    assert(SDL_PeepEvents(&e, 1, SDL_GETEVENT, frame_type, frame_type) == 1);
    assert(e.wheel.x == 0 && e.wheel.y == 0);
    assert(e.wheel.which == (N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y));

    pointer_ready(second, second->pending, 0);
    expect_scroll_source(first, false);
    expect_scroll_source(second, false);

    remove_global(NULL, registry, 2);
    add_pointer_seat(3);
    expect_scroll_source(first, true);
    remove_global(NULL, registry, 3);
    expect_scroll_source(first, false);

    n2t_gui_wayland_scroll_quit();
    wl_display_disconnect(display);
    close(pair[1]);
}

int main(void)
{
    assert(SDL_Init(SDL_INIT_EVENTS));
    frame_type = SDL_RegisterEvents(1);
    assert(frame_type);
    seat s = {.focused = true};
    for (int inverted = 0; inverted < 2; inverted++) {
        if (inverted) {
            direction(&s, NULL, WL_POINTER_AXIS_HORIZONTAL_SCROLL, WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED);
            direction(&s, NULL, WL_POINTER_AXIS_VERTICAL_SCROLL, WL_POINTER_AXIS_RELATIVE_DIRECTION_INVERTED);
        }
        value120(&s, NULL, WL_POINTER_AXIS_HORIZONTAL_SCROLL, -60);
        discrete(&s, NULL, WL_POINTER_AXIS_VERTICAL_SCROLL, 2);
        frame(&s, NULL);
        SDL_Event e;
        assert(SDL_PeepEvents(&e, 1, SDL_GETEVENT, frame_type, frame_type) == 1);
        assert(e.wheel.x == -0.5f && e.wheel.y == -2);
    }
    test_multi_seat_fallback();
    SDL_Quit();
    return 0;
}
