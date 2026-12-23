// SDL dummy viewer for the production LD_PRELOAD probe.
#include "game-scene.h"

int main(void)
{
    check(SDL_Init(SDL_INIT_VIDEO));
    SDL_Window *window = SDL_CreateWindow("Mock", W, H + 4, 0);
    check(window != NULL);
    SDL_Renderer *renderer = SDL_CreateRenderer(window, "software");
    check(renderer != NULL);
    SDL_Surface *stamp = SDL_CreateSurface(GAME_BITS * GAME_BLOCK, 2 * GAME_BLOCK,
                                           SDL_PIXELFORMAT_XRGB8888);
    check(stamp != NULL);
    SDL_FRect dst = {0, 4, stamp->w, stamp->h};
    unsigned input = 0;
    for (unsigned tick = 1; ; ++tick) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) return input != 20;
            if (event.type == SDL_EVENT_KEY_DOWN) {
                check(event.key.scancode == SDL_SCANCODE_A + input);
                ++input;
            }
        }
        game_stamp(stamp, tick, input);
        SDL_Texture *texture = SDL_CreateTextureFromSurface(renderer, stamp);
        check(texture && SDL_RenderTexture(renderer, texture, NULL, &dst));
        check(SDL_RenderPresent(renderer));
        SDL_DestroyTexture(texture);
        SDL_Delay(16);
    }
}
