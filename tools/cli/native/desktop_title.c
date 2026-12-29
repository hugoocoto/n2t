#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include "desktop_title.h"
#include <errno.h>
#include <sys/socket.h>
#include <unistd.h>

SDL_AppResult n2t_gui_iterate(void *appstate);

SDL_AppResult SDL_AppIterate(void *appstate)
{
    int fd = n2t_desktop_title_fd;
    if (fd >= 0) {
        char packet[4097], title[4096];
        bool updated = false;
        for (unsigned attempt = 0; attempt < 128; ++attempt) {
            ssize_t n = recv(fd, packet, sizeof packet, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            if (n <= 0) {
                close(fd);
                n2t_desktop_title_fd = -1;
                break;
            }
            if (n > 1 && n <= 4096 && packet[n - 1] == '\n') {
                SDL_memcpy(title, packet, n - 1);
                title[n - 1] = 0;
                updated = true;
            }
        }
        if (updated) {
            SDL_Window **windows = SDL_GetWindows(NULL);
            if (windows && windows[0])
                SDL_SetWindowTitle(windows[0], title);
            SDL_free(windows);
        }
    }
    return n2t_gui_iterate(appstate);
}
