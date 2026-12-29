#define _DARWIN_C_SOURCE
#include "flag.h"
#include "n2t_client.h"
#include "n2t_grid.h"
#include "n2t_utf8.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint32_t fg, bg;
    uint16_t style;
    unsigned width;
    uint64_t generation;
    char text[4 * 65 + 1]; /* One VT codepoint and up to 64 combining codepoints. */
} cell;

typedef struct {
    cell *cells;
    unsigned cols, rows, cw, ch;
    unsigned ox, oy;
    uint32_t background;
    uint64_t generation;
    bool supported, cursor, measured;
    unsigned x, y;
} grid;

typedef struct {
    n2t_client *client;
    const char *name;
    uint32_t session, surface, target;
    uint32_t width, height;
    unsigned cols, rows;
    bool spectator, locked, fixed, drawing, unsupported, committed;
    n2t_buf pending;
    grid screen;
} viewer;

static volatile sig_atomic_t stopped, resized, suspend_requested, active;
static struct termios saved;

static void on_signal(int sig)
{
    if (sig == SIGWINCH || sig == SIGCONT) resized = 1;
    else if (sig == SIGTSTP) suspend_requested = 1;
    else stopped = 1;
}

static void restore(void)
{
    if (!active) return;
    while (tcsetattr(STDIN_FILENO, TCSANOW, &saved) && errno == EINTR) {}
    static const char reset[] = "\033[0m\033[?7h\033[?25h\033[?1049l";
    for (size_t pos = 0; pos < sizeof reset - 1;) {
        ssize_t n = write(STDOUT_FILENO, reset + pos, sizeof reset - 1 - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pos += n;
    }
    active = false;
}

static void fatal_signal(int sig)
{
    restore();
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(sig); /* SA_RESETHAND restored the default disposition. */
    _exit(128 + sig);
}

static int raw_tty(void)
{
    struct termios raw = saved;
    raw.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~OPOST;
    raw.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag = (raw.c_cflag & ~(CSIZE | PARENB)) | CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    active = true;
    while (tcsetattr(STDIN_FILENO, TCSANOW, &raw))
        if (errno != EINTR) return -errno;
    fputs("\033[?1049h\033[?25l\033[?7l\033[2J\033[HWaiting for surface...  Ctrl+] to leave", stdout);
    return fflush(stdout) ? -EIO : 0;
}

static int enter_tty(void)
{
    if (tcgetattr(STDIN_FILENO, &saved)) return -errno;
    if (atexit(restore)) return -ENOMEM;
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGCONT};
    for (size_t i = 0; i < sizeof signals / sizeof *signals; ++i)
        if (sigaction(signals[i], &action, NULL)) return -errno;
    action.sa_handler = fatal_signal;
    action.sa_flags = SA_RESETHAND;
    sigfillset(&action.sa_mask);
    const int fatal[] = {SIGABRT, SIGSEGV, SIGBUS, SIGFPE};
    for (size_t i = 0; i < sizeof fatal / sizeof *fatal; ++i)
        if (sigaction(fatal[i], &action, NULL)) return -errno;
    return raw_tty();
}

static int size_grid(grid *g, unsigned cols, unsigned rows)
{
    if (!cols || !rows || cols > 131072 / rows) return -EINVAL;
    if (cols == g->cols && rows == g->rows) return 0;
    cell *cells = calloc(cols * rows, sizeof *cells);
    if (!cells) return -ENOMEM;
    unsigned copy = cols < g->cols ? cols : g->cols;
    for (unsigned y = 0; y < rows && y < g->rows; ++y)
        memcpy(cells + y * cols, g->cells + y * g->cols, copy * sizeof *cells);
    free(g->cells);
    g->cells = cells;
    g->cols = cols;
    g->rows = rows;
    return 0;
}

static bool writable(const viewer *v)
{
    return v->surface && v->screen.supported && !v->spectator && !v->locked;
}

static int resize(viewer *v)
{
    grid *g = &v->screen;
    if (!writable(v) || v->fixed) return 0;
    return n2t_client_send_resize(v->client, v->surface, v->cols * g->cw, v->rows * g->ch, 1);
}

static void put_cell(cell *dst, n2t_cell c)
{
    int width;
    n2t_string s = c.grapheme;
    /* Remote text must never inject terminal controls, even in a valid UTF-8 string. */
    if (!s.len) s = (n2t_string){" ", 1};
    unsigned char first = s.data[0];
    if (s.len >= sizeof dst->text || first < 32 || first == 127 ||
        (first == 0xc2 && s.len > 1 && (unsigned char)s.data[1] < 0xa0) ||
        !n2t_utf8_valid(s.data, s.len) ||
        n2t_utf8_next(s.data, s.len, &width) != s.len) {
        s = (n2t_string){"?", 1};
        width = 1;
    }
    dst->width = width;
    dst->fg = c.fg;
    dst->bg = c.bg;
    dst->style = c.style;
    memcpy(dst->text, s.data, s.len);
    dst->text[s.len] = 0;
}

static int apply_delta(viewer *v, n2t_draw_cell_grid_delta d, bool first)
{
    grid *g = &v->screen;
    if (d.cell_w) g->cw = d.cell_w;
    if (d.cell_h) g->ch = d.cell_h;
    if (d.cell_w && d.cell_h) g->measured = true;
    if (first) {
        /* Terminal margins are symmetric. Preserve whole-cell translations of other grids. */
        g->ox = d.x > 0 ? d.x % g->cw : 0;
        g->oy = d.y > 0 ? d.y % g->ch : 0;
        if (d.x == d.y && d.x > 0) g->ox = g->oy = d.x;
    }
    int rc = size_grid(g, 1 + (v->width - 1) / g->cw, 1 + (v->height - 1) / g->ch);
    if (rc) return rc;
    while (d.cells.len) {
        n2t_cell c;
        int n = n2t_decode_cell(&c, d.cells.data, d.cells.len);
        if (n <= 0) return -EPROTO;
        d.cells.data += n;
        d.cells.len -= n;
        int64_t x = d.x + (int64_t)c.col * g->cw - g->ox;
        int64_t y = d.y + (int64_t)c.row * g->ch - g->oy;
        if (x >= 0 && y >= 0 && x / g->cw < g->cols && y / g->ch < g->rows) {
            cell *dst = &g->cells[y / g->ch * g->cols + x / g->cw];
            put_cell(dst, c);
            dst->generation = g->generation;
        }
    }
    return 0;
}

static int draw(viewer *v)
{
    grid *g = &v->screen;
    bool raster = v->unsupported;
    n2t_draw_iter it;
    n2t_bytes commands = {v->pending.data, v->pending.len};
    int rc = n2t_draw_iter_init_commands(&it, commands);
    if (rc) return rc;
    if (!it.remaining) v->unsupported = true;
    /* Each committed list replaces the old one, even without CLEAR. */
    ++g->generation;
    g->background = 0;
    g->cursor = false;
    bool cleared = false, have_grid = false;
    n2t_draw_command cmd;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        switch (cmd.header.opcode) {
        case N2T_DRAW_CLEAR:
            cleared = true;
            have_grid = false;
            if (!it.depth && (cmd.body.clear.color & 255) == 255) v->unsupported = raster;
            g->background = cmd.body.clear.color;
            /* A list can contain many clears. Invalidate old cells in constant time. */
            ++g->generation;
            g->cursor = false;
            break;
        case N2T_DRAW_CELL_GRID_DELTA:
            rc = apply_delta(v, cmd.body.cell_grid_delta, !have_grid);
            if (rc) return rc;
            have_grid = true;
            break;
        case N2T_DRAW_FILL_RECT: {
            /* shortcut: infer a blank cursor from a small fill until grid metrics allow alignment checks. */
            n2t_draw_fill_rect r = cmd.body.fill_rect;
            bool blank_cursor = cleared && !g->measured && r.w <= 32 && r.h <= 64;
            int64_t x = (int64_t)r.x - g->ox, y = (int64_t)r.y - g->oy;
            if (cleared && !have_grid && !g->ox && !g->oy) {
                /* All cursor styles end at the bottom of their cell. */
                int64_t pad = (y + r.h) % g->ch;
                if (pad > 0 && x >= pad && y >= pad && !((x - pad) % g->cw)) {
                    x -= pad;
                    y -= pad;
                }
            }
            bool aligned = r.w <= g->cw && r.h <= g->ch && !(x % g->cw) &&
                           y % g->ch + r.h == g->ch && (r.w == g->cw || r.h == g->ch);
            if (g->cursor || x < 0 || y < 0 || !r.w || !r.h || (!blank_cursor && !aligned)) {
                v->unsupported = true;
                break;
            }
            g->cursor = true;
            g->x = x / g->cw;
            g->y = y / g->ch;
            break;
        }
        default:
            v->unsupported = true;
        }
    }
    return rc;
}

static void color(FILE *out, unsigned code, uint32_t rgba)
{
    fprintf(out, "\033[%u;2;%u;%u;%um", code, rgba >> 24, rgba >> 16 & 255, rgba >> 8 & 255);
}

static int paint(const viewer *v, FILE *out)
{
    const grid *g = &v->screen;
    fputs("\033[?25l\033[0m", out);
    if (!g->supported) {
        const char *banner = v->cols >= 45 ? "Graphical surface - use SDL  (Ctrl+] to exit)" :
                             v->cols >= 20 ? "Graphics require SDL" : "Use SDL";
        unsigned n = strlen(banner);
        if (n > v->cols) n = v->cols;
        fprintf(out, "\033[2J\033[%u;%uH\033[1;7m%.*s\033[0m",
                (v->rows + 1) / 2, (v->cols - n) / 2 + 1, (int)n, banner);
    } else {
        color(out, 48, g->background);
        fputs("\033[2J", out);
        const cell *last = NULL;
        for (unsigned y = 0; y < g->rows && y < v->rows; ++y) {
            unsigned next = g->cols;
            for (unsigned x = 0; x < g->cols && x < v->cols; ++x) {
                const cell *c = &g->cells[y * g->cols + x];
                if (c->generation != g->generation || !c->width || x + c->width > v->cols) continue;
                if (x != next) fprintf(out, "\033[%u;%uH", y + 1, x + 1);
                if (!last || c->fg != last->fg || c->bg != last->bg || c->style != last->style) {
                    fprintf(out, "\033[0%s%s%s%sm",
                            c->style & N2T_CELL_STYLE_BOLD ? ";1" : "",
                            c->style & N2T_CELL_STYLE_ITALIC ? ";3" : "",
                            c->style & N2T_CELL_STYLE_UNDERLINE ? ";4" : "",
                            c->style & N2T_CELL_STYLE_STRIKETHROUGH ? ";9" : "");
                    /* The VT producer already swaps the colors for inverse video. */
                    color(out, 38, c->fg);
                    color(out, 48, c->bg ? c->bg : g->background);
                    last = c;
                }
                fputs(c->text, out);
                next = x + c->width;
                x = next - 1;
            }
        }
        fputs("\033[0m", out);
        if (g->cursor && g->x < v->cols && g->y < v->rows)
            fprintf(out, "\033[%u;%uH\033[?25h", g->y + 1, g->x + 1);
    }
    return fflush(out) || ferror(out) ? -EIO : 0;
}

typedef struct {
    n2t_key_event key;
    char text[5];
} input;

static unsigned csi_key(unsigned char final, unsigned number)
{
    static const unsigned char tilde[] = {
        [1] = 0x4a, 0x49, 0x4c, 0x4d, 0x4b, 0x4e, 0x4a, 0x4d,
        [11] = 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, [17] = 0x3f, 0x40, 0x41, 0x42, 0x43,
        [23] = 0x44, 0x45
    };
    if (final == '~') return number < sizeof tilde ? tilde[number] : 0;
    if (final >= 'A' && final <= 'D') return (unsigned[]){0x52, 0x51, 0x4f, 0x50}[final - 'A'];
    if (final >= 'P' && final <= 'S') return 0x3a + final - 'P';
    if (final == 'H') return 0x4a;
    if (final == 'F') return 0x4d;
    if (final == 'Z') return 0x2b;
    return 0;
}

/* Return bytes consumed, or zero to wait for a split escape or UTF-8 character. */
static size_t parse_input(const char *s, size_t len, bool timeout, input *event)
{
    *event = (input){.key.action = N2T_KEY_ACTION_PRESS};
    n2t_key_event *key = &event->key;
    size_t off = s[0] == 27;
    if (off && len == 1) {
        if (!timeout) return 0;
        key->hid_usage = 0x29;
        return 1;
    }
    unsigned char c = s[off];
    if (off && (c == '[' || c == 'O') && (len > 2 || !timeout)) {
        unsigned number = 0, mod = 0;
        bool second = false, invalid = false;
        for (size_t i = 2; i < len; ++i) {
            unsigned char b = s[i];
            if (b >= 0x40 && b <= 0x7e) {
                if (invalid || mod > 8) return i + 1;
                key->hid_usage = csi_key(b, number);
                unsigned flags = mod ? mod - 1 : 0;
                if ((flags & 1) || b == 'Z') key->modifiers |= N2T_MODIFIER_SHIFT;
                if (flags & 2) key->modifiers |= N2T_MODIFIER_ALT;
                if (flags & 4) key->modifiers |= N2T_MODIFIER_CTRL;
                return i + 1;
            }
            unsigned *value = second ? &mod : &number;
            if (b == ';' && !second) second = true;
            else if (b >= '0' && b <= '9' && *value < 100) *value = *value * 10 + b - '0';
            else invalid = true;
        }
        return timeout || len >= 32 ? len : 0;
    }
    if (off) key->modifiers = N2T_MODIFIER_ALT;
    if (c == 127 || c == 8) key->hid_usage = 0x2a;
    else if (c == '\t') key->hid_usage = 0x2b;
    else if (c == '\r') key->hid_usage = 0x28;
    else if (c == 27) key->hid_usage = 0x29;
    else if (c <= 26) {
        key->modifiers |= N2T_MODIFIER_CTRL;
        key->hid_usage = c ? c + 3 : 0x2c;
    } else if (c == 28 || c == 30 || c == 31) {
        /* Ctrl+6 and Ctrl+7 encode RS and US without needing shifted layout text. */
        key->modifiers |= N2T_MODIFIER_CTRL;
        key->hid_usage = c == 28 ? 0x31 : c == 30 ? 0x23 : 0x24;
    } else if (off && c < 127) {
        /* US keyboard usages 4..39 and 44..56. */
        const char *map = "abcdefghijklmnopqrstuvwxyz1234567890     -=[]\\ ;'`,./";
        const char *shift = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()     _+{}| :\"~<>?";
        const char *p = strchr(map, c);
        if (c == ' ') key->hid_usage = 0x2c;
        else if (p) key->hid_usage = p - map + 4;
        else if ((p = strchr(shift, c))) {
            key->hid_usage = p - shift + 4;
            key->modifiers |= N2T_MODIFIER_SHIFT;
        }
    } else if (c >= 32) {
        if (off) {
            key->hid_usage = 0x29;
            key->modifiers = 0;
            return 1;
        }
        size_t n = c < 128 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (c >= 0x80 && (c < 0xc2 || c > 0xf4)) return 1;
        if (len < n) {
            for (size_t i = 1; i < len; ++i)
                if ((s[i] & 0xc0) != 0x80) return 1;
            return 0;
        }
        utf8proc_int32_t cp;
        if (n2t_utf8_decode(s, len, &cp) != (int)n) return 1;
        memcpy(event->text, s, n);
        return n;
    }
    return off + 1;
}

static int forward(viewer *v, input event)
{
    if (!writable(v)) return 0;
    if (event.text[0]) return n2t_client_send_text(v->client, v->surface, event.text);
    if (!event.key.hid_usage) return 0;
    int rc = n2t_client_send_key(v->client, v->surface, &event.key);
    event.key.action = N2T_KEY_ACTION_RELEASE;
    return rc ? rc : n2t_client_send_key(v->client, v->surface, &event.key);
}

static int forward_input(viewer *v, char *buf, size_t *used, bool timeout)
{
    const char *quit = memchr(buf, 0x1d, *used);
    size_t end = quit ? (size_t)(quit - buf) : *used;
    size_t pos = 0;
    while (pos < end) {
        input event;
        size_t n = parse_input(buf + pos, end - pos, timeout && !quit, &event);
        if (!n) break;
        int rc = forward(v, event);
        if (rc) return rc;
        pos += n;
    }
    if (quit) {
        int rc = n2t_client_flush(v->client, 500);
        return rc ? rc : 1;
    }
    *used -= pos;
    memmove(buf, buf + pos, *used);
    return 0;
}

static uint32_t parse_id(const char *s)
{
    if (!s || !*s || strspn(s, "0123456789") != strlen(s)) return 0;
    errno = 0;
    unsigned long id = strtoul(s, NULL, 10);
    return !errno && id <= UINT32_MAX ? id : 0;
}

static int select_session(viewer *v, n2t_bytes data)
{
    const char *resolved = v->name ? getenv("N2T_VIEW_SESSION_ID") : NULL;
    uint32_t id = parse_id(resolved ? resolved : v->name), match = 0;
    bool exact = false, ambiguous = false;
    while (data.len) {
        n2t_session_info session;
        int n = n2t_decode_session_info(&session, data.data, data.len);
        if (n <= 0 || !session.session_id) return -EPROTO;
        if (!v->name) {
            match = session.session_id;
            break;
        }
        if (id == session.session_id) {
            if (exact) return -EPROTO;
            exact = true;
            match = id;
        } else if (!resolved && !exact && strlen(v->name) == session.name.len &&
                   !memcmp(v->name, session.name.data, session.name.len)) {
            if (match) ambiguous = true;
            match = session.session_id;
        }
        data.data += n;
        data.len -= n;
    }
    if (!exact && ambiguous) return -EINVAL;
    if (!match) return -ENOENT;
    v->session = match;
    int rc = n2t_client_session_attach(v->client, v->session, v->spectator);
    if (!rc && v->target) rc = n2t_client_surface_attach(v->client, v->target);
    return rc;
}

static int focus(viewer *v)
{
    if (!writable(v)) return 0;
    int rc = n2t_client_send_focus(v->client, v->surface, true);
    return rc ? rc : resize(v);
}

#define DECODE(type) n2t_##type m; \
    if (n2t_decode_##type(&m, data, len) != (int)len) return -EPROTO

static int dispatch(viewer *v, n2t_header h, const uint8_t *data, size_t len, FILE *out)
{
    uint32_t id = h.target_id;
    switch (h.opcode) {
    case N2T_OP_SESSION_LIST_REPLY: {
        DECODE(session_list_reply);
        return select_session(v, m.sessions);
    }
    case N2T_OP_ERROR: {
        DECODE(error);
        return m.code < 0 && m.code != INT32_MIN ? m.code : -EPROTO;
    }
    case N2T_OP_SHARE_POLICY: {
        DECODE(share_policy);
        if (id != v->session) return 0;
        v->locked = m.read_only;
        v->fixed = m.resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED;
        return focus(v);
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        if (!id || !m.width || !m.height) return -EPROTO;
        if ((v->surface && id != v->surface) || (v->target && id != v->target)) return 0;
        v->surface = id;
        if (v->width != m.width || v->height != m.height) {
            v->width = m.width;
            v->height = m.height;
            n2t_buf_clear(&v->pending);
            v->drawing = v->unsupported = false;
        }
        break;
    }
    case N2T_OP_SURFACE_DESTROY:
        if (id == v->surface) stopped = 1;
        break;
    case N2T_OP_DRAW_LIST: {
        if (!id || id != v->surface) break;
        DECODE(draw_list);
        v->drawing = true;
        return n2t_buf_write(&v->pending, m.commands.data, m.commands.len);
    }
    case N2T_OP_RASTER_TILE:
        /* Older servers may ignore the negotiated capability. */
        if (id == v->surface) v->unsupported = true;
        break;
    case N2T_OP_FRAME_COMMIT: {
        DECODE(frame_commit);
        if (id == v->surface) {
            grid *g = &v->screen;
            if (v->drawing || v->unsupported || !v->committed) {
                bool supported = g->supported;
                unsigned cw = g->cw, ch = g->ch;
                int rc = v->drawing ? draw(v) : 0;
                n2t_buf_clear(&v->pending);
                if (rc) return rc;
                g->supported = v->drawing && !v->unsupported;
                if (!supported && g->supported) rc = focus(v);
                else if (cw != g->cw || ch != g->ch) rc = resize(v);
                if (!rc) rc = paint(v, out);
                if (rc) return rc;
            }
            v->committed = true;
            v->drawing = v->unsupported = false;
        }
        return n2t_client_frame_ack(v->client, id, m.sequence, 2);
    }
    }
    return 0;
}
#undef DECODE

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int tty_size(viewer *v)
{
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws)) return -errno;
    v->cols = ws.ws_col ? ws.ws_col : 80;
    v->rows = ws.ws_row ? ws.ws_row : 24;
    return 0;
}

static int run(viewer *v)
{
    n2t_client *c = v->client;
    int role = v->spectator ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
    int rc = n2t_client_handshake(c, role, N2T_CAP_DRAW_LIST | N2T_CAP_SHARING, "n2t-tui");
    if (rc) return rc;
    if (!(n2t_client_get_info(c)->caps & N2T_CAP_DRAW_LIST)) return -ENOTSUP;
    if ((rc = tty_size(v)) || (rc = enter_tty()) || (rc = n2t_client_session_list(c))) return rc;

    char buf[512];
    size_t used = 0;
    int64_t deadline = 0;
    while (!stopped) {
        if (suspend_requested) {
            suspend_requested = 0;
            restore();
            if (raise(SIGSTOP)) return -errno;
            if ((rc = raw_tty())) return rc;
            resized = 1;
        }
        if (resized) {
            resized = 0;
            if ((rc = tty_size(v)) || (rc = resize(v))) return rc;
            if (v->committed && (rc = paint(v, stdout))) return rc;
        }
        rc = n2t_client_step(c, 0);
        if (rc < 0) return rc;
        bool received = rc == 1;
        if (received) {
            n2t_header h;
            const uint8_t *data;
            size_t len;
            int fd;
            rc = n2t_client_poll_frame(c, &h, &data, &len, &fd);
            if (fd >= 0) close(fd);
            if (rc != 1) return rc < 0 ? rc : -EPROTO;
            if ((rc = dispatch(v, h, data, len, stdout))) return rc;
            if (stopped) break;
        }
        struct pollfd fds[] = {
            {STDIN_FILENO, POLLIN, 0}, {n2t_client_fd(c), POLLIN, 0},
            {n2t_client_want_write(c) ? n2t_client_write_fd(c) : -1, POLLOUT, 0}
        };
        int wait = used && buf[0] == 27 ? (int)(deadline - now_ms()) : 250;
        if (received) wait = 0;
        if (poll(fds, 3, wait > 0 ? wait : 0) < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (fds[0].revents) {
            ssize_t n = read(STDIN_FILENO, buf + used, sizeof buf - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? -errno : 0;
            used += n;
            deadline = now_ms() + 50;
        }
        if (used) {
            rc = forward_input(v, buf, &used, now_ms() >= deadline);
            if (rc) return rc < 0 ? rc : 0;
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *uri, *session, *surface, *readonly;
    flag_program(.help = "View a text grid in this terminal. Press Ctrl+] to leave.");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1, .help = "Session name or ID (default: first session)");
    flag_add(&surface, "--surface", .nargs = 1, .help = "Surface ID within the session");
    flag_add(&readonly, "--read-only", .help = "Attach as spectator");
    if (flag_parse(&argc, &argv)) return 1;
    n2t_grid metrics = n2t_grid_env();
    viewer v = {.name = session, .target = parse_id(surface), .spectator = readonly != NULL,
                .pending.limit = N2T_MAX_PAYLOAD_LEN - 4, .screen = {.cw = metrics.cw, .ch = metrics.ch}};
    if (argc != 1 || (surface && !v.target && strcmp(surface, "0"))) {
        flag_show_help(STDERR_FILENO);
        flag_free();
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    int rc = -ENOTTY;
    if (isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
        v.client = n2t_client_connect_uri(uri, NULL);
        rc = v.client ? run(&v) : -errno;
        restore();
    }
    if (rc) {
        const char *why = rc == -ENOENT && v.client ? "Session or surface not found" : strerror(-rc);
        fprintf(stderr, "n2t-tui: %s\n", why);
    }
    n2t_client_destroy(v.client);
    n2t_buf_free(&v.pending);
    free(v.screen.cells);
    flag_free();
    return rc ? 1 : 0;
}
