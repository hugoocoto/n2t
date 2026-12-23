#define N2T_GUI_WAYLAND_SCROLL
#include "../gui/n2t_gui_wayland_scroll.c"
#include <assert.h>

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
    SDL_Quit();
    return 0;
}
