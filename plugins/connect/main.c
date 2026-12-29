#include "n2t_ui.h"

enum { LOGIN, SECRET, CONFIRM, NOTICE };
enum { COLS = 80, ROWS = 15, PAGE = 7 };

static int dialog_height(int mode, int ch)
{
    int minimum = (PAGE + 5) * ch + 36;
    return mode == CONFIRM && minimum > ROWS * ch ? minimum : ROWS * ch;
}

#ifndef N2T_CONNECT_TEST
#include "n2t_log.h"
#include "n2t_utf8.h"
#include "n2t_gui_render.h"
#include <poll.h>
#include <signal.h>
#include <sodium.h>
#ifdef __linux__
#include <sys/prctl.h>
#else
#include <sys/resource.h>
#endif
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static const char more[] = "PgDn   Read full prompt";
typedef struct {
    char text[1023];
    size_t cursor, scroll;
    const char *rejected;
} field;

static struct {
    int mode, focus, cols, height, top, lines;
    bool cancelled, yes;
    n2t_ui popup;
    char *page;
    field input[2];
    const char *prompt, *error;
    n2t_grid grid;
    n2t_theme theme;
    n2t_draw_builder draw;
    n2t_gui_renderer *gui;
} ui;

static const char *login_error(const char *s, bool host)
{
    if (!*s) return host ? "Enter a host" : "Enter a user";
    if (!SDL_isalnum((unsigned char)*s) && *s != '_')
        return host ? "Start host with A-Z a-z 0-9 or _"
                    : "Start user with A-Z a-z 0-9 or _";
    for (; *s; ++s)
        if (!SDL_isalnum((unsigned char)*s) && !strchr(host ? "_.-:" : "_.-", *s))
            return host ? "Host allows only A-Z a-z 0-9 _ . - :"
                        : "User allows only A-Z a-z 0-9 _ . -";
    return NULL;
}

static const char *validate_login(bool submit)
{
    for (int i = 0; i < 2; ++i) {
        field *f = &ui.input[i];
        const char *error = f->rejected;
        if (!error && (submit || *f->text)) error = login_error(f->text, i);
        if (error) {
            if (submit) ui.focus = i;
            return error;
        }
    }
    if (strlen(ui.input[0].text) + strlen(ui.input[1].text) > 510)
        return "Shorten user and host to 510 total";
    return NULL;
}

static void edit(SDL_Keycode key, bool ctrl, const char *insert)
{
    field *f = &ui.input[ui.focus];
    char *s = f->text;
    size_t len = strlen(s), start = f->cursor, end = start;
    if (key == SDLK_LEFT || key == SDLK_BACKSPACE)
        start = n2t_utf8_prev(s, start);
    else if (key == SDLK_RIGHT || key == SDLK_DELETE)
        end += n2t_utf8_next(s + end, len - end, NULL);
    if (key == SDLK_HOME || (ctrl && key == SDLK_A)) f->cursor = 0;
    else if (key == SDLK_END || (ctrl && key == SDLK_E)) f->cursor = len;
    else if (key == SDLK_LEFT) f->cursor = start;
    else if (key == SDLK_RIGHT) f->cursor = end;
    else {
        if (ctrl && key == SDLK_U) {
            start = 0;
            end = len;
        }
        size_t n = strlen(insert);
        if (!n && start == end && !(ctrl && key == SDLK_U)) return;
        bool multiline = strpbrk(insert, "\r\n") != NULL;
        if (!n2t_utf8_valid(insert, n)) {
            ui.error = f->rejected = "Invalid UTF-8. Ctrl+U clears field";
            return;
        }
        if (multiline || len - (end - start) + n >= sizeof f->text) {
            f->rejected = multiline ? "Use one line. Ctrl+U clears field"
                                    : "Too long. Ctrl+U clears field";
            ui.error = f->rejected;
            return;
        }
        f->rejected = NULL;
        memmove(s + start + n, s + end, len - end + 1);
        memcpy(s + start, insert, n);
        len = len - (end - start) + n;
        f->cursor = 0;
        while (f->cursor < start + n)
            f->cursor += n2t_utf8_next(s + f->cursor, len - f->cursor, NULL);
        sodium_memzero(s + strlen(s), sizeof f->text - strlen(s));
        ui.error = ui.mode == LOGIN ? validate_login(false) : NULL;
    }
}

static int label(int x, int y, const char *s, uint32_t color)
{
    return n2t_grid_text(&ui.draw, x * ui.grid.cw, y * ui.grid.ch, s, color);
}

static int box(int x, int y, int w, uint32_t color)
{
    return n2t_grid_fill(&ui.draw, x * ui.grid.cw, y * ui.grid.ch,
                         w * ui.grid.cw, ui.grid.ch, color);
}

static int fields(void) { return ui.mode == LOGIN ? 2 : ui.mode == SECRET; }
static int field_row(int i) { return ui.mode == LOGIN ? 4 + 3 * i : 10; }

static bool draw_fields(void)
{
    int w = ui.cols, cw = ui.grid.cw, ch = ui.grid.ch;
    for (int i = 0; i < fields(); ++i) {
        field *f = &ui.input[i];
        int y = field_row(i), width = w - 6, col = 0;
        size_t len = strlen(f->text);
        f->scroll = 0;
        for (size_t j = 0; j < f->cursor;) {
            int cells;
            j += n2t_utf8_next(f->text + j, len - j, &cells);
            col += ui.mode == SECRET ? 1 : cells;
            while (col >= width) {
                f->scroll += n2t_utf8_next(f->text + f->scroll, len - f->scroll, &cells);
                col -= ui.mode == SECRET ? 1 : cells;
            }
        }
        const char *name = ui.mode == SECRET ? "Answer (hidden)" : i ? "Host" : "User";
        if (label(2, y - 1, name, i == ui.focus ? ui.theme.accent : ui.theme.fg) ||
            box(2, y, w - 4, ui.theme.status_bg)) return false;
        char mask[COLS];
        const char *visible = f->text + f->scroll;
        size_t count = 0;
        if (ui.mode == SECRET) {
            for (size_t j = f->scroll; j < len && count < (size_t)width; ++count)
                j += n2t_utf8_next(f->text + j, len - j, NULL);
            memset(mask, '*', count);
            visible = mask;
        } else count = n2t_utf8_fit(visible, len - f->scroll, width);
        if (n2t_grid_span(&ui.draw, 3 * cw, y * ch, visible, count, ui.theme.status_fg))
            return false;
        if (i == ui.focus && n2t_grid_fill(&ui.draw, (3 + col) * cw,
                                          y * ch, 2, ch, ui.theme.cursor)) return false;
    }
    const char *action[] = {"Connect", "Submit", NULL, "Close"};
    const char *hint = "Esc   Cancel";
    if (ui.mode == LOGIN) hint = "Tab   Next field     Enter   Connect";
    if (ui.top + PAGE < ui.lines) hint = more;
    if (label(2, 13, ui.error ? ui.error : hint, ui.error ? ui.theme.base[8] : ui.theme.fg) ||
        (ui.mode != NOTICE && (box(w - 25, 12, 10, ui.theme.selection) ||
         label(w - 23, 12, "Cancel", ui.theme.fg))) ||
        box(w - 13, 12, 11, ui.theme.accent) ||
        label(w - 11, 12, action[ui.mode], ui.theme.bg))
        return false;
    return true;
}

static bool draw(n2t_confirm_result *result)
{
    int w = ui.cols, cw = ui.grid.cw, ch = ui.grid.ch;
    const char *head[] = {"Connect over SSH", "SSH authentication",
                          "SSH confirmation", "SSH notice"};
    n2t_ui_begin(&ui.popup, &ui.draw, w * cw, ui.height);
    int columns = w - 2;
    if (ui.mode == CONFIRM) columns = w - (16 + cw - 1) / cw;
    else if (label(2, 1, head[ui.mode], ui.theme.accent)) return false;

    char *page = ui.page;
    ui.lines = 0;
    const char *end = ui.prompt + strlen(ui.prompt);
    for (const char *p = ui.prompt; p < end;) {
        const char *line = p;
        const char *space = NULL;
        for (int left = columns; left && p < end && *p != '\n';) {
            int cells;
            size_t n = n2t_utf8_next(p, end - p, &cells);
            if (cells > left) break;
            if (*p == ' ') space = p + 1;
            p += n;
            left -= cells;
        }
        if (space && *p && *p != '\n' && *p != ' ') p = space;
        int row = ui.lines++ - ui.top;
        if (row >= 0 && row < PAGE) {
            if (ui.mode == CONFIRM) {
                memcpy(page, line, p - line);
                page += p - line;
                *page++ = '\n';
            } else if (p != line && n2t_grid_span(&ui.draw, cw, (2 + row) * ch, line,
                                                   p - line, ui.theme.fg)) return false;
        }
        if (*p == '\n') ++p;
    }
    if (ui.mode == CONFIRM) {
        // Reserve the page and scroll hint so the buttons stay put while paging.
        for (int i = ui.lines - ui.top; i <= PAGE; ++i) *page++ = '\n';
        strcpy(page, ui.top + PAGE < ui.lines ? more : "");
        *result = n2t_ui_confirm_modal(&ui.popup, head[CONFIRM], ui.page, ui.yes);
    } else if (!draw_fields()) return false;
    if (n2t_ui_end(&ui.popup)) return false;
    n2t_bytes data;
    return !n2t_draw_builder_finish(&ui.draw, &data) &&
           !n2t_gui_renderer_apply_draw_list(ui.gui, 1, data.data, data.len) &&
           !n2t_gui_renderer_present(ui.gui, 1, w * cw, ui.height);
}

static bool dialog(SDL_Renderer *renderer)
{
    struct pollfd out = {.fd = STDOUT_FILENO};
    bool dirty = true;
    for (;;) {
        n2t_confirm_result result = N2T_CONFIRM_NONE;
        if (dirty && !draw(&result)) return false;
        if (result == N2T_CONFIRM_NO) goto cancel;
        if (result == N2T_CONFIRM_YES && ui.top + PAGE >= ui.lines) return true;
        dirty = false;
        if (poll(&out, 1, 0) > 0) return false;
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, 200)) continue;
        dirty = true;
        bool submit = false;
        if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
            goto cancel;
        if (e.type == SDL_EVENT_KEY_DOWN) {
            SDL_Keycode key = e.key.key;
            bool ctrl = e.key.mod & SDL_KMOD_CTRL;
            if (key == SDLK_PAGEUP || key == SDLK_PAGEDOWN)
                ui.top += key == SDLK_PAGEUP ? -PAGE : PAGE;
            else if (ui.mode == CONFIRM) {
                if (e.key.repeat) continue;
                uint32_t mods = (ctrl ? N2T_MODIFIER_CTRL : 0) |
                                (e.key.mod & SDL_KMOD_SHIFT ? N2T_MODIFIER_SHIFT : 0) |
                                (e.key.mod & SDL_KMOD_ALT ? N2T_MODIFIER_ALT : 0) |
                                (e.key.mod & SDL_KMOD_GUI ? N2T_MODIFIER_SUPER : 0);
                result = n2t_ui_confirm_key(SDL_GetScancodeFromKey(key, NULL), mods, &ui.yes);
                if (result == N2T_CONFIRM_NO) goto cancel;
                submit = ui.popup.modal && result == N2T_CONFIRM_YES;
            } else if (key == SDLK_ESCAPE) goto cancel;
            else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
                if (e.key.repeat) continue;
                submit = true;
            } else if (key == SDLK_TAB && ui.mode == LOGIN)
                ui.focus ^= 1;
            else if (ui.mode <= SECRET) {
                if ((ctrl && key == SDLK_V) || (key == SDLK_INSERT && (e.key.mod & SDL_KMOD_SHIFT))) {
                    char *paste = SDL_GetClipboardText();
                    if (paste) {
                        edit(0, false, paste);
                        sodium_memzero(paste, strlen(paste));
                        SDL_free(paste);
                    }
                } else edit(key, ctrl, "");
            }
        } else if (e.type == SDL_EVENT_TEXT_INPUT && ui.mode <= SECRET)
            edit(0, false, e.text.text);
        else if (e.type == SDL_EVENT_MOUSE_WHEEL)
            ui.top -= e.wheel.y > 0 ? 1 : -1;
        else if ((e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                  (ui.mode == CONFIRM && e.type == SDL_EVENT_MOUSE_BUTTON_UP)) &&
                 e.button.button == SDL_BUTTON_LEFT) {
            if (!SDL_ConvertEventToRenderCoordinates(renderer, &e)) return false;
            if (ui.mode == CONFIRM) {
                n2t_ui_feed_pointer(&ui.popup, &(n2t_pointer_event){
                    .x = e.button.x, .y = e.button.y, .button = 1,
                    .action = e.button.down ? N2T_POINTER_ACTION_PRESS : N2T_POINTER_ACTION_RELEASE});
                continue;
            }
            int x = e.button.x / ui.grid.cw, y = e.button.y / ui.grid.ch;
            if (ui.mode != NOTICE && y == 12 && x >= ui.cols - 25 && x < ui.cols - 15) goto cancel;
            if (y == 12 && x >= ui.cols - 13 && x < ui.cols - 2) submit = true;
            for (int i = 0; i < fields(); ++i) {
                if (y != field_row(i)) continue;
                ui.focus = i;
                field *f = &ui.input[i];
                size_t len = strlen(f->text);
                f->cursor = f->scroll;
                for (int left = x - 3; left > 0 && f->cursor < len;) {
                    int cells;
                    size_t n = n2t_utf8_next(f->text + f->cursor, len - f->cursor, &cells);
                    left -= ui.mode == SECRET ? 1 : cells;
                    if (left >= 0) f->cursor += n;
                }
            }
        } else {
            dirty = e.type == SDL_EVENT_WINDOW_EXPOSED || e.type == SDL_EVENT_WINDOW_SHOWN ||
                    e.type == SDL_EVENT_WINDOW_RESIZED || e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                    e.type == SDL_EVENT_WINDOW_FOCUS_GAINED || e.type == SDL_EVENT_WINDOW_RESTORED;
        }
        ui.top = SDL_clamp(ui.top, 0, SDL_max(0, ui.lines - PAGE));
        if (!submit) continue;
        if (ui.mode == LOGIN) ui.error = validate_login(true);
        if (ui.error) continue;
        if (ui.mode == CONFIRM && ui.top + PAGE < ui.lines) continue;
        return true;
    }
cancel:
    ui.cancelled = true;
    return false;
}

static bool start(SDL_Window *window, SDL_Renderer *renderer, const char *path, float size)
{
    ui.gui = n2t_gui_renderer_create(renderer, path, size, &ui.theme);
    if (!ui.gui || n2t_draw_builder_init(&ui.draw)) return false;
    if (!SDL_SetRenderLogicalPresentation(renderer, ui.cols * ui.grid.cw, ui.height,
                                           SDL_LOGICAL_PRESENTATION_STRETCH) ||
        !SDL_ShowWindow(window)) return false;
    if (ui.mode == LOGIN && !SDL_StartTextInput(window)) return false;
    if (ui.mode == SECRET) {
        SDL_PropertiesID props = SDL_CreateProperties();
        bool ok = props && SDL_SetNumberProperty(props, SDL_PROP_TEXTINPUT_TYPE_NUMBER,
                                                  SDL_TEXTINPUT_TYPE_TEXT_PASSWORD_HIDDEN) &&
                  SDL_SetBooleanProperty(props, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false) &&
                  SDL_StartTextInputWithProperties(window, props);
        SDL_DestroyProperties(props);
        if (!ok) return false;
    }
    n2t_ui_init(&ui.popup, &ui.theme, ui.grid.cw, ui.grid.ch);
    if (ui.mode == CONFIRM) {
        ui.page = malloc(strlen(ui.prompt) + PAGE + 1 + sizeof more);
        if (!ui.page) return false;
    }
    bool ok = dialog(renderer);
    free(ui.page);
    return ok;
}

static bool answer(void)
{
    if (ui.mode == NOTICE) return true;
    char *a = ui.mode == CONFIRM ? "yes" : ui.input[0].text;
    char *b = ui.mode == LOGIN ? ui.input[1].text : "";
    struct iovec line[] = {{a, strlen(a)}, {"@", ui.mode == LOGIN}, {b, strlen(b)}, {"\n", 1}};
    return writev(STDOUT_FILENO, line, 4) == (ssize_t)(strlen(a) + strlen(b) + 1 + (ui.mode == LOGIN));
}

static int fatal(const char *reason)
{
    n2t_log_msg(N2T_LOG_ERROR, "%s", reason);
    return 1;
}

int main(int argc, char **argv)
{
    n2t_log_init("n2t-connect");
    n2t_log_crash_init();
    n2t_log_msg(N2T_LOG_INFO, "starting");
    if (argc != 2) return fatal("expected one prompt");
    const char *hint = getenv("SSH_ASKPASS_PROMPT");
    ui.prompt = argv[1];
    if (!strcmp(ui.prompt, "--login")) {
        ui.mode = LOGIN;
        ui.prompt = "";
    } else if (hint && !strcmp(hint, "none")) ui.mode = NOTICE;
    else if ((hint && !strcmp(hint, "confirm")) || SDL_strcasestr(ui.prompt, "yes/no") ||
             SDL_strcasestr(ui.prompt, "key fingerprint")) ui.mode = CONFIRM;
    else ui.mode = SECRET;

    struct stat st;
    if (fstat(STDOUT_FILENO, &st) ||
        (ui.mode == SECRET && !S_ISFIFO(st.st_mode) && !S_ISSOCK(st.st_mode)))
        return fatal("invalid output channel");
    signal(SIGPIPE, SIG_IGN);
#ifdef __linux__
    if (prctl(PR_SET_DUMPABLE, 0L)) return fatal("cannot disable core dumps");
#else
    if (setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0})) return fatal("cannot disable core dumps");
#endif
    SDL_SetHintWithPriority(SDL_HINT_EVENT_LOGGING, "0", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_IME_IMPLEMENTED_UI, "composition,candidates", SDL_HINT_OVERRIDE);
    const char *path = NULL;
    float size = N2T_GUI_DEFAULT_FONT_SIZE;
    if (!n2t_gui_terminal_font(&path, &size)) return fatal("invalid font settings");
    if (!SDL_Init(SDL_INIT_VIDEO)) return fatal("video initialization failed");
    if (!strcmp(SDL_GetCurrentVideoDriver(), "x11")) SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    const char *title[] = {"n2t  ·  Connect", "n2t  ·  SSH authentication",
                           "n2t  ·  SSH confirmation", "n2t  ·  SSH notice"};
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    // Wayland's software renderer can clip the first frame to the initial window size.
    ui.grid.cw = n2t_grid_dimension(getenv("N2T_TERM_CELL_W"));
    ui.grid.ch = n2t_grid_dimension(getenv("N2T_TERM_CELL_H"));
    if ((!ui.grid.cw || !ui.grid.ch) &&
        !n2t_gui_measure_font(path, size, &ui.grid.cw, &ui.grid.ch))
        ui.grid = n2t_grid_env();
    ui.theme = n2t_theme_env();
    SDL_Rect bounds;
    bool ok = SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &bounds);
    if (ok) {
        ui.cols = SDL_clamp((bounds.w - 24) / ui.grid.cw, 40, COLS);
        ui.height = dialog_height(ui.mode, ui.grid.ch);
        int w = ui.cols * ui.grid.cw, h = ui.height;
        float scale = SDL_min(1.0f, SDL_min((bounds.w - 24) / (float)w, bounds.h / (float)h));
        ok = scale > 0 && SDL_CreateWindowAndRenderer(title[ui.mode], w * scale, h * scale,
                                                      SDL_WINDOW_HIDDEN, &window, &renderer) &&
             start(window, renderer, path, size);
    }
    if (ok) {
        ok = answer();
        if (!ok) n2t_log_msg(N2T_LOG_ERROR, "response write failed");
    } else if (!ui.cancelled) n2t_log_msg(N2T_LOG_ERROR, "dialog failed");
    sodium_memzero(ui.input, sizeof ui.input);
    n2t_draw_builder_free(&ui.draw);
    n2t_gui_renderer_destroy(ui.gui);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return ok || (ui.mode == LOGIN && ui.cancelled) ? 0 : 1;
}
#endif
