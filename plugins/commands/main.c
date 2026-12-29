#include "n2t_sandbox.h"
#include "n2t_client.h"
#include "n2t_commands.h"
#include "n2t_ui.h"
#include "n2t_utf8.h"
#include "flag.h"
#include <poll.h>
#include <sodium.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static const char descriptor[] = {
#include "manifest.h"
    0};

typedef struct {
    n2t_commands *commands;
    n2t_command_focus focus;
    n2t_client *client, *manager;
    n2t_draw_builder draw;
    n2t_grid grid;
    uint32_t surface, viewer, request;
    uint64_t sequence, prompt_frame;
    uint8_t launch[16];
    char label[1801]; // Server session names can be up to 1800 bytes.
    int width, height, scroll;
    bool help, stop_visible;
} desktop;

static bool load_config(n2t_commands *commands, const char *path, const char *prefix)
{
    char file[PATH_MAX];
    bool optional = !path;
    if (!path) {
        const char *home = getenv("XDG_CONFIG_HOME");
        bool xdg = home && *home == '/';
        if (!xdg) home = getenv("HOME");
        if (!home || *home != '/') return n2t_commands_load(commands, NULL, prefix, NULL);
        if (snprintf(file, sizeof file, "%s%s/n2t/cli.lua", home, xdg ? "" : "/.config") >=
            (int)sizeof file) {
            fprintf(stderr, "Config path too long\n");
            return false;
        }
        path = file;
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        if (optional && errno == ENOENT) return n2t_commands_load(commands, NULL, prefix, NULL);
        perror(path);
        return false;
    }
    char *source = NULL;
    size_t cap = 0;
    ssize_t n = getdelim(&source, &cap, 0, f);
    bool ok = n > 0 && feof(f) && n2t_commands_load(commands, source, prefix, NULL);
    if (!ok) fprintf(stderr, "Cannot load configuration from %s\n", path);
    free(source);
    fclose(f);
    return ok;
}

static n2t_command_help rows[256];

static size_t check_modes(n2t_commands *commands, n2t_command_focus f)
{
    if (f.app) {
        if (!strcmp(f.app, "files"))
            f.editing = true;
        else if (!strcmp(f.app, "image") || !strcmp(f.app, "pdf") ||
                 !strcmp(f.app, "layout") || !strcmp(f.app, "web"))
            f.prompt = true;
        else
            return 0;
    } else if (!strcmp(f.component, "picker")) {
        f.editing = true;
        size_t conflicts = n2t_commands_resolve(commands, &f);
        f.configurable = true;
        conflicts += n2t_commands_resolve(commands, &f);
        f.configurable = false;
        f.form = true;
        f.session_list = false;
        return conflicts + n2t_commands_resolve(commands, &f);
    } else if (!strcmp(f.component, "overview"))
        f.editing = true;
    else
        return 0;
    return n2t_commands_resolve(commands, &f);
}

static size_t inspect(desktop *d, bool dump, bool check, bool all)
{
    n2t_command_focus f = d->focus;
    f.session_id = f.launch_id = 1;
    f.manageable = f.accept_allowed = f.session_list = true;
    const char *contexts[] = {NULL,    "overview", "picker", "search", "files",
                              "image", "pdf",      "board",  "demo",   "layout", "web"};
    size_t conflicts = 0;
    for (size_t i = 0; i < (all ? sizeof contexts / sizeof *contexts : 1); i++) {
        if (i) {
            f.component = i <= 3 ? contexts[i] : NULL;
            f.app = f.component ? NULL : contexts[i];
        }
        if (check) conflicts += check_modes(d->commands, f);
        conflicts += n2t_commands_resolve(d->commands, &f);
        if (!dump) continue;
        size_t count = n2t_commands_help(d->commands, rows, 256);
        for (size_t j = 0; j < count; j++) {
            n2t_command_help *r = &rows[j];
            if (i && strncmp(r->id, contexts[i], strlen(contexts[i]))) continue;
            printf("%s\t%s\t", r->id, r->description);
            for (size_t k = 0; k < r->count; k++)
                printf("%s%s", k ? " / " : "", r->keys[k]);
            putchar('\n');
        }
    }
    return conflicts;
}

static int draw_stop(desktop *d, n2t_stop_choice choice, n2t_pointer_event *pointer)
{
    n2t_ui ui;
    int cw = d->grid.cw, ch = d->grid.ch;
    n2t_ui_init(&ui, NULL, cw, ch);
    if (pointer) {
        // Probe each edge independently. The command engine pairs them across frame ACKs.
        pointer->action = N2T_POINTER_ACTION_PRESS;
        n2t_ui_feed_pointer(&ui, pointer);
        pointer->action = N2T_POINTER_ACTION_RELEASE;
        n2t_ui_feed_pointer(&ui, pointer);
    }
    char suffix[48], title[sizeof d->label + 64];
    snprintf(suffix, sizeof suffix, " (#%u) for all viewers?", (unsigned)d->focus.session_id);
    int cols = (d->width - 16) / cw - 5 - (int)strlen(suffix);
    bool shorten = n2t_utf8_width(d->label, strlen(d->label)) > cols;
    int n = n2t_utf8_fit(d->label, strlen(d->label), cols - shorten);
    snprintf(title, sizeof title, "Stop %.*s%s%s", n, d->label, shorten ? "…" : "", suffix);
    int h = 2 * ch + 28;
    n2t_ui_begin(&ui, &d->draw, d->width, d->height);
    d->stop_visible = d->height >= h && d->width >= 13 * cw + 48 &&
                      d->width >= n2t_utf8_width(title, strlen(title)) * cw + 16;
    if (!d->stop_visible) {
        n2t_ui_label(&ui, "Resize to confirm or Esc to cancel", ui.theme.accent);
        return n2t_ui_end(&ui);
    }
    n2t_ui_begin_modal(&ui, title, d->width, h);
    n2t_ui_begin_row(&ui, ch + 8, 0, cw);
    bool confirm = choice == N2T_STOP_CONFIRM;
    bool cancel = n2t_ui_button(&ui, N2T_STOP_CANCEL, confirm ? "Cancel" : "[Cancel]");
    bool stop = n2t_ui_button(&ui, N2T_STOP_CONFIRM, confirm ? "[Stop]" : "Stop");
    n2t_ui_end_row(&ui);
    n2t_ui_end_modal(&ui);
    int rc = n2t_ui_end(&ui);
    return rc ? rc : cancel ? N2T_STOP_CANCEL : stop ? N2T_STOP_CONFIRM : N2T_STOP_NONE;
}

static int draw_help(desktop *d)
{
    n2t_ui ui;
    int cw = d->grid.cw, ch = d->grid.ch;
    int count = n2t_commands_help(d->commands, rows, 256);
    int page = (d->height - 20) / ch - 1; // Modal padding and title gap.
    if (page < 1) page = 1;
    if (d->scroll > count - page) d->scroll = count - page;
    if (d->scroll < 0) d->scroll = 0;
    n2t_ui_init(&ui, NULL, cw, ch);
    n2t_ui_begin(&ui, &d->draw, d->width, d->height);
    n2t_ui_begin_modal(&ui, "Commands    j/k or arrows: scroll    PgUp/PgDn    Esc/q: close",
                       d->width, d->height);
    n2t_ui_begin_column(&ui, 0, 0, 0);
    for (int i = d->scroll; i < count && i < d->scroll + page; i++) {
        n2t_command_help *r = &rows[i];
        n2t_ui_begin_row(&ui, ch, 0, 2 * cw);
        int cols = 0;
        for (size_t j = 0; j < r->count; j++) {
            n2t_ui_label(&ui, r->keys[j], ui.theme.base[11]);
            cols += n2t_utf8_width(r->keys[j], strlen(r->keys[j])) + 2;
        }
        if (cols < 33) {
            n2t_ui_begin_column(&ui, (33 - cols) * cw, 0, 0);
            n2t_ui_end_column(&ui);
        }
        n2t_ui_label(&ui, r->description, ui.theme.status_fg);
        n2t_ui_end_row(&ui);
    }
    n2t_ui_end_column(&ui);
    n2t_ui_end_modal(&ui);
    return n2t_ui_end(&ui);
}

static int render(desktop *d)
{
    n2t_draw_builder *b = &d->draw;
    n2t_stop_choice stop = d->manager ? n2t_commands_stop_choice(d->commands) : N2T_STOP_NONE;
    int rc;
    if (stop)
        rc = draw_stop(d, stop, NULL);
    else if (d->help)
        rc = draw_help(d);
    else {
        n2t_draw_builder_reset(b);
        rc = n2t_draw_builder_clear(b, &(n2t_draw_clear){0});
    }
    if (!rc) rc = n2t_client_send_draw_list(d->client, d->surface, b);
    if (!rc) rc = n2t_client_frame_commit(d->client, d->surface, ++d->sequence);
    d->prompt_frame = stop && d->stop_visible ? d->sequence : 0;
    return rc;
}

static bool help_key(desktop *d, n2t_command_event e)
{
    if (e.type == N2T_CMD_UP) return false;
    if (e.type == N2T_CMD_REPEAT && (e.usage == 41 || e.usage == 20)) return false;
    switch (e.usage) {
    case 41:
    case 20: d->help = false; break;
    case 13:
    case 81: d->scroll++; break;
    case 14:
    case 82: d->scroll--; break;
    case 78: d->scroll += 8; break;
    case 75: d->scroll -= 8; break;
    default: return false;
    }
    return true;
}

static n2t_command_result dispatch(desktop *d, n2t_command_event e)
{
    n2t_command_result r = n2t_commands_event(d->commands, e);
    if (d->surface && r.route == N2T_CMD_INVOKE && !strcmp(r.id, "desktop.help")) {
        e.type = N2T_CMD_BLUR;
        n2t_commands_event(d->commands, e);
        d->help = true;
        d->scroll = 0;
    }
    return r;
}

static int timestamp(n2t_command_event *e)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -errno;
    e->ms = (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    return 0;
}

static int input(desktop *d, uint16_t op, const uint8_t *data, size_t len)
{
    n2t_command_event e = {.epoch = d->focus.epoch};
    int status = timestamp(&e);
    if (status) return status;
    switch (op) {
    case N2T_OP_INPUT_SOURCE: {
        n2t_input_source s;
        if (n2t_decode_input_source(&s, data, len) != (int)len) return -EPROTO;
        if (d->viewer && d->viewer != s.viewer_id) return -EACCES;
        d->viewer = s.viewer_id;
        if (s.epoch < d->focus.epoch) return -EPROTO;
        if (s.epoch != d->focus.epoch) {
            d->focus.epoch = s.epoch;
            d->help = false;
            n2t_commands_resolve(d->commands, &d->focus);
            return render(d);
        }
        if (s.kind) return 0;
        e.type = N2T_CMD_BLUR;
        break;
    }
    case N2T_OP_KEY_EVENT: {
        n2t_key_event k;
        if (n2t_decode_key_event(&k, data, len) != (int)len || k.action > N2T_KEY_ACTION_REPEAT)
            return -EPROTO;
        e.type = k.action == N2T_KEY_ACTION_PRESS     ? N2T_CMD_DOWN
                 : k.action == N2T_KEY_ACTION_RELEASE ? N2T_CMD_UP
                                                      : N2T_CMD_REPEAT;
        // shortcut: HID identifies held keys until the wire supplies logical keys and press serials.
        e.serial = e.usage = e.chord.key = k.hid_usage;
        if (k.modifiers & N2T_MODIFIER_CTRL) e.chord.mods |= N2T_CHORD_CTRL;
        if (k.modifiers & N2T_MODIFIER_ALT) e.chord.mods |= N2T_CHORD_ALT;
        if (k.modifiers & N2T_MODIFIER_SHIFT) e.chord.mods |= N2T_CHORD_SHIFT;
        if (k.modifiers & N2T_MODIFIER_SUPER) e.chord.mods |= N2T_CHORD_SUPER;
        if (d->help) return help_key(d, e) ? render(d) : 0;
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        n2t_scroll_event s;
        if (n2t_decode_scroll_event(&s, data, len) != (int)len) return -EPROTO;
        if (!d->help) return 0;
        d->scroll += (s.dy < 0) - (s.dy > 0);
        return render(d);
    }
    case N2T_OP_POINTER_EVENT: {
        n2t_pointer_event p;
        if (n2t_decode_pointer_event(&p, data, len) != (int)len) return -EPROTO;
        if (p.action != N2T_POINTER_ACTION_PRESS && p.action != N2T_POINTER_ACTION_RELEASE) return 0;
        e.type = p.action == N2T_POINTER_ACTION_PRESS ? N2T_CMD_POINTER : N2T_CMD_POINTER_UP;
        n2t_stop_choice choice = n2t_commands_stop_choice(d->commands);
        if (p.button == 1 && choice) {
            int hit = draw_stop(d, choice, &p);
            if (hit < 0) return hit;
            e.hit = hit;
        }
        break;
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        n2t_surface_configure s;
        if (n2t_decode_surface_configure(&s, data, len) != (int)len) return -EPROTO;
        d->width = s.width;
        d->height = s.height;
        e.type = N2T_CMD_RESIZE;
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        n2t_resize_event s;
        if (n2t_decode_resize_event(&s, data, len) != (int)len) return -EPROTO;
        d->width = s.width;
        d->height = s.height;
        e.type = N2T_CMD_RESIZE;
        break;
    }
    case N2T_OP_FRAME_ACK: {
        n2t_frame_ack a;
        if (n2t_decode_frame_ack(&a, data, len) != (int)len) return -EPROTO;
        if (!d->prompt_frame || a.sequence != d->prompt_frame) return 0;
        d->prompt_frame = 0;
        e.type = N2T_CMD_PRESENTED;
        break;
    }
    case N2T_OP_FOCUS_EVENT: {
        n2t_focus_event f;
        if (n2t_decode_focus_event(&f, data, len) != (int)len) return -EPROTO;
        if (f.focused) return 0;
        e.type = N2T_CMD_BLUR;
        break;
    }
    case N2T_OP_TEXT_INPUT: e.type = N2T_CMD_TEXT; break;
    case N2T_OP_TEXT_EDITING: e.type = N2T_CMD_PREEDIT; break;
    default: return 0;
    }
    n2t_stop_choice before = n2t_commands_stop_choice(d->commands);
    n2t_command_result r = dispatch(d, e);
    if (r.route == N2T_CMD_INVOKE && d->help) return render(d);
    // The host can pipe resolved IDs to the owner selected for this focus.
    if (r.route == N2T_CMD_INVOKE) return puts(r.id) == EOF || fflush(stdout) ? -EIO : 0;
    if (r.route == N2T_CMD_CONFIRMED) {
        if (d->focus.read_only || r.session_id != d->focus.session_id ||
            r.launch_id != d->focus.launch_id)
            return -EACCES;
        n2t_session_stop stop = {++d->request, r.session_id, {d->launch, sizeof d->launch}};
        int rc = n2t_client_session_stop(d->manager, &stop);
        if (rc) return rc;
        d->focus.session_id = d->focus.launch_id = 0;
        d->focus.manageable = false;
        n2t_commands_resolve(d->commands, &d->focus);
    }
    if (before != n2t_commands_stop_choice(d->commands) || e.type == N2T_CMD_RESIZE ||
        (before && e.type == N2T_CMD_BLUR))
        return render(d);
    return 0;
}

// A private UI grant cannot manage sessions. Watch the captured pair on a separate grant.
static int management(desktop *d, const n2t_header *h, const uint8_t *data, size_t len)
{
    n2t_management_reply reply;
    if (n2t_client_decode_management(&reply, h, data, len)) return -EPROTO;
    if (h->opcode == N2T_OP_SESSION_RESULT) return 0;
    if (h->opcode == N2T_OP_MGMT_ERROR) {
        fprintf(stderr, "Session request failed (code %u)\n", (unsigned)reply.mgmt_error.code);
        return -EACCES;
    }
    bool snapshot = h->opcode == N2T_OP_SESSION_SNAPSHOT;
    if (!snapshot && h->opcode != N2T_OP_SESSION_EVENT) return -EPROTO;
    n2t_bytes list = snapshot ? reply.session_snapshot.sessions : reply.session_event.row;
    while (list.len) {
        n2t_managed_info info;
        int n = n2t_decode_managed_info(&info, list.data, list.len);
        if (n <= 0) return -EPROTO;
        list.data += n;
        list.len -= n;
        if (info.session_id != d->focus.session_id) continue;
        if (!info.managed || info.launch_id.len != sizeof d->launch ||
            memcmp(info.launch_id.data, d->launch, sizeof d->launch) ||
            (!snapshot && reply.session_event.change >= N2T_SESSION_CHANGE_EXITED))
            return -ESTALE;
        if (info.name.len >= sizeof d->label) return -EMSGSIZE;
        if (d->focus.launch_id && strlen(d->label) == info.name.len &&
            !memcmp(d->label, info.name.data, info.name.len))
            return 0;
        memcpy(d->label, info.name.data, info.name.len);
        d->label[info.name.len] = 0;
        // The engine token denotes this process's sole, immutable launch UUID.
        d->focus.launch_id = 1;
        d->focus.manageable = true;
        n2t_commands_resolve(d->commands, &d->focus);
        n2t_commands_event(d->commands,
                           (n2t_command_event){.type = N2T_CMD_RENAME, .epoch = d->focus.epoch});
        return d->surface && (d->help || n2t_commands_stop_choice(d->commands)) ? render(d) : 0;
    }
    return snapshot ? -ESTALE : 0;
}

// In route mode stdin owns input. Keep servicing the surface until a byte is ready.
static int wait_input(desktop *d, uint32_t session, bool routing)
{
    n2t_client *c = d->client;
    int rc = 0;
    while (!rc) {
        n2t_header h;
        const uint8_t *data;
        size_t len;
        int fd;
        n2t_client *source = c;
        if (d->manager || (routing && d->surface)) {
            if (d->manager) {
                rc = n2t_client_step(d->manager, 0);
                if (rc == 1) source = d->manager;
            }
            if (!rc) rc = n2t_client_step(c, 0);
            if (!rc) {
                int other = routing ? STDIN_FILENO : n2t_client_fd(d->manager);
                struct pollfd fds[] = {{n2t_client_fd(c), POLLIN, 0}, {other, POLLIN, 0}};
                if (n2t_client_want_write(c)) fds[0].events |= POLLOUT;
                if (n2t_client_want_write(d->manager)) fds[1].events |= POLLOUT;
                if (poll(fds, 2, -1) < 0) {
                    if (errno == EINTR) continue;
                    return -errno;
                }
                if (routing && fds[1].revents) return 1;
                continue;
            }
        } else
            rc = n2t_client_step(c, -1);
        if (rc < 0) return rc;
        if (n2t_client_poll_frame(source, &h, &data, &len, &fd) != 1) return -EPROTO;
        if (fd >= 0) {
            close(fd);
            return -EPROTO;
        }
        if (source == d->manager) {
            rc = management(d, &h, data, len);
            continue;
        }
        rc = 0;
        if (h.opcode == N2T_OP_ERROR || h.opcode == N2T_OP_MGMT_ERROR) return -EPROTO;
        if (!d->surface && !session && h.opcode == N2T_OP_SESSION_CREATE) {
            n2t_session_create s;
            if (n2t_decode_session_create(&s, data, len) != (int)len || !s.session_id) return -EPROTO;
            session = s.session_id;
            rc = n2t_client_surface_create(c, session, d->width, d->height, 1);
        } else if (!d->surface && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == session) {
            n2t_surface_create s;
            if (n2t_decode_surface_create(&s, data, len) != (int)len || !s.surface_id) return -EPROTO;
            d->surface = s.surface_id;
            d->width = s.width;
            d->height = s.height;
            rc = n2t_client_surface_title(c, d->surface, "Commands");
            if (!rc) rc = render(d);
        } else if (d->surface && h.target_id == d->surface) {
            if (h.opcode == N2T_OP_SURFACE_DESTROY) return 0;
            if (!routing || h.opcode == N2T_OP_SURFACE_CONFIGURE || h.opcode == N2T_OP_RESIZE_EVENT)
                rc = input(d, h.opcode, data, len);
        }
    }
    return rc;
}

static uint32_t number(const char *s)
{
    if (!s || !*s || s[strspn(s, "0123456789")]) return 0;
    errno = 0;
    unsigned long n = strtoul(s, NULL, 10);
    return errno || n > UINT32_MAX ? 0 : (uint32_t)n;
}

static bool bit(const char *s)
{
    return !strcmp(s, "0") || !strcmp(s, "1");
}

static int route(desktop *d, uint32_t session)
{
    char app[64], context[64], line[4096 + 1];
    uint64_t held[256] = {0}, serial = 0, paired = 0;
    bool read_only = d->focus.read_only;
    char chunk[4096];
    size_t pos = 0, end = 0;
    // Local tokens enable prompt requests only. The host owns the real target and confirmation.
    d->focus.session_id = d->focus.launch_id = 1;
    d->focus.manageable = d->focus.session_list = d->focus.accept_allowed = true;
    n2t_commands_resolve(d->commands, &d->focus);
    int rc = 0;
    for (;;) {
        bool redraw = false;
        size_t len = 0;
        for (;;) {
            if (pos == end) {
                if (d->client) {
                    int ready = wait_input(d, session, true);
                    if (ready <= 0) return ready;
                }
                ssize_t count = read(STDIN_FILENO, chunk, sizeof chunk);
                if (count < 0 && errno == EINTR) continue;
                if (count < 0) return -errno;
                if (!count) {
                    if (!len) return 0;
                    break;
                }
                pos = 0;
                end = count;
            }
            char ch = chunk[pos++];
            if (ch == '\n') break;
            if (len < sizeof line) line[len++] = ch;
        }

        const char *reply = "consume", *invoke = NULL;
        bool quit = false;
        if (len == sizeof line || memchr(line, '\0', len)) goto respond;
        line[len] = '\0';
        bool text = !strncmp(line, "text ", 5);
        char *fields[6], *save;
        size_t n = 0;
        for (char *p = strtok_r(line, " \t\r\n", &save); p && n < 6;
             p = strtok_r(NULL, " \t\r\n", &save))
            fields[n++] = p;

        quit = n == 1 && !strcmp(fields[0], "quit");
        n2t_command_event e = {.epoch = d->focus.epoch};
        if (n == 4 && !strcmp(fields[0], "context") && strlen(fields[1]) < sizeof app &&
            strlen(fields[2]) < sizeof context && bit(fields[3])) {
            strcpy(app, fields[1]);
            strcpy(context, fields[2]);
            bool component = !strcmp(context, "picker") || !strcmp(context, "overview") ||
                             !strcmp(context, "search") || !strcmp(context, "modal");
            d->focus.app = component || !strcmp(app, "-") ? NULL : app;
            d->focus.component = component ? context : NULL;
            d->focus.read_only = read_only || *fields[3] == '1';
            d->focus.epoch++;
            n2t_commands_resolve(d->commands, &d->focus);
            if (d->help) {
                reply = "help 0";
                redraw = true;
            }
            d->help = false;
        } else if (n == 2 && !strcmp(fields[0], "focus") && bit(fields[1])) {
            if (*fields[1] == '0') {
                e.type = N2T_CMD_CLOSE;
                n2t_commands_event(d->commands, e);
                memset(held, 0, sizeof held);
                paired = 0;
            }
            reply = "pass";
        } else if (text) {
            // shortcut: pair one commit with the latest press until the host supplies serials.
            e.type = N2T_CMD_TEXT;
            e.serial = paired;
            paired = 0;
            if (n2t_commands_event(d->commands, e).route == N2T_CMD_PASS && !d->help)
                reply = "pass";
        } else if (n == 5 && !strcmp(fields[0], "key") && bit(fields[3]) && bit(fields[4])) {
            unsigned key = number(fields[1]), mods = number(fields[2]);
            if ((!key && !n2t_chord_parse(fields[1], &e.chord)) || key >= 256 ||
                (e.chord.mods & N2T_CHORD_LEADER) || mods > 15 || (!mods && strcmp(fields[2], "0")))
                goto respond;
            if (key) e.chord.key = key;
            e.chord.mods |= mods;
            e.usage = e.chord.key;
            e.type = *fields[3] == '0' ? N2T_CMD_UP
                     : *fields[4] == '1' ? N2T_CMD_REPEAT : N2T_CMD_DOWN;
            rc = timestamp(&e);
            if (rc) break;
            if (e.type == N2T_CMD_DOWN && !held[e.usage]) held[e.usage] = ++serial;
            e.serial = held[e.usage];
            if (e.type == N2T_CMD_UP)
                held[e.usage] = 0;
            else if (e.usage < 224 || e.usage > 231)
                paired = e.serial;
            if (d->help) {
                redraw = help_key(d, e);
                if (!d->help) reply = "help 0";
                goto respond;
            }
            n2t_command_result r = dispatch(d, e);
            if (d->help) {
                reply = "help 1";
                redraw = true;
            } else if (r.route == N2T_CMD_PASS)
                reply = "pass";
            else if (r.route == N2T_CMD_INVOKE || r.route == N2T_CMD_PROMPT)
                invoke = r.id;
        }
    respond:
        if (redraw) {
            rc = render(d);
            if (!rc) rc = n2t_client_flush(d->client, 3000);
            if (rc) break;
        }
        if ((invoke ? printf("invoke %s\n", invoke) : puts(reply)) < 0 || fflush(stdout)) {
            rc = -EIO;
            break;
        }
        if (quit) break;
    }
    return rc;
}

static int run(desktop *d, uint32_t session, bool routing)
{
    n2t_client *c = d->client;
    uint64_t caps = N2T_CAP_DRAW_LIST | N2T_CAP_INPUT_CONTEXT;
    int rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, caps, "n2t-commands");
    if (rc) return rc;
    caps = n2t_client_get_info(c)->caps;
    if (!(caps & N2T_CAP_DRAW_LIST)) return -ENOTSUP;
    if (d->manager) {
        uint64_t required = N2T_CAP_SESSION_MANAGE | N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH;
        rc = n2t_client_handshake(d->manager, N2T_CLIENT_ROLE_PLUGIN, required, "commands");
        if (rc) return rc;
        if ((n2t_client_get_info(d->manager)->caps & required) != required) return -EACCES;
        rc = n2t_client_session_watch(d->manager, &(n2t_session_watch){++d->request, 1});
        if (rc) return rc;
    }
    n2t_commands_resolve(d->commands, &d->focus);
    rc = session ? n2t_client_session_attach(c, session, false)
                 : n2t_client_session_create(c, "n2t-commands");
    if (!rc && session) rc = n2t_client_surface_create(c, session, d->width, d->height, 1);
    if (rc) return rc;
    return routing ? route(d, session) : wait_input(d, session, false);
}

static n2t_client *admitted(const char *fd)
{
    n2t_transport *t = n2t_transport_unix_from_fd(number(fd));
    if (!t) return NULL;
    n2t_client *client = n2t_client_from_transport(t);
    if (!client) n2t_transport_destroy(t);
    return client;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--n2t-describe")) return fputs(descriptor, stdout) == EOF;
    const char *uri, *session, *path, *prefix, *dump, *check, *app, *context, *ro, *target, *launch,
        *fd, *manager, *routing;
    desktop d = {.grid = n2t_grid_env(), .width = 960, .height = 600};
    flag_program(.help = "Resolve destination shortcuts and draw desktop command overlays.");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&fd, "--fd", .nargs = 1, .help = "Admitted desktop UI socket");
    flag_add(&session, "--session", .nargs = 1, .help = "Existing UI session");
    flag_add(&path, "--config", .nargs = 1, .help = "Destination cli.lua");
    flag_add(&prefix, "--prefix", .nargs = 1, .help = "Override the configured leader");
    flag_add(&routing, "--route",
             .help = "Route stdin events (USB key or chord name, mods Ctrl=1 Alt=2 Shift=4 Super=8)");
    flag_add(&dump, "--dump-help", .help = "Print effective bindings");
    flag_add(&check, "--check-mappings", .help = "Fail on conflicting mappings");
    flag_add(&app, "--app", .nargs = 1, .help = "Focused application ID");
    flag_add(&context, "--context", .nargs = 1, .help = "overview, picker or search");
    flag_add(&ro, "--read-only", .help = "Restrict commands to private spectator UI");
    flag_add(&target, "--target", .nargs = 1, .help = "Focused session ID");
    flag_add(&launch, "--launch-id", .nargs = 1, .help = "Focused session launch UUID in hex");
    flag_add(&manager, "--manager-fd", .nargs = 1, .help = "Admitted stop grant for the focused pair");
    if (flag_parse(&argc, &argv)) return 1;
    if (argc != 1 || (session && !number(session)) ||
        (fd && (number(fd) < 3 || number(fd) > INT_MAX)) ||
        (context && (app || (strcmp(context, "overview") && strcmp(context, "picker") &&
                             strcmp(context, "search")))) ||
        ((manager || target || launch) &&
         (ro || !fd || number(manager) < 3 || number(manager) > INT_MAX ||
          number(manager) == number(fd) || !number(target) || !launch || strlen(launch) != 32 ||
          sodium_hex2bin(d.launch, sizeof d.launch, launch, 32, NULL, NULL, NULL)))) {
        flag_show_help(STDERR_FILENO);
        flag_free();
        return 1;
    }
    d.focus = (n2t_command_focus){.app = context ? NULL : (app ? app : "term"),
                                  .component = context,
                                  .private_ui = true,
                                  .read_only = ro != NULL,
                                  .session_id = number(target),
                                  .session_list = target != NULL};
    char host[256] = "local";
    if (gethostname(host, sizeof host)) strcpy(host, "local");
    d.commands = n2t_commands_new(host, stderr);
    int rc = -EINVAL;
    if (d.commands && load_config(d.commands, path, prefix)) {
        if (dump || check) {
            size_t conflicts = inspect(&d, dump != NULL, check != NULL, !app && !context);
            rc = check && conflicts ? 1 : 0;
        } else if (routing && !fd) {
            rc = n2t_sandbox_no_fs();
            if (!rc) rc = route(&d, 0);
        } else {
            d.client = fd ? admitted(fd) : n2t_client_connect_uri(uri, NULL);
            if (routing) manager = NULL; // The routing host owns stop confirmation.
            if (d.client && manager) d.manager = admitted(manager);
            rc = d.client && (!manager || d.manager) ? n2t_draw_builder_init(&d.draw) : -errno;
            if (!rc) {
                rc = n2t_sandbox_no_fs();
                if (!rc) rc = run(&d, number(session), routing != NULL);
                n2t_draw_builder_free(&d.draw);
            }
            n2t_client_destroy(d.manager);
            n2t_client_destroy(d.client);
        }
    }
    if (rc < 0) fprintf(stderr, "n2t-commands: %s\n", strerror(-rc));
    n2t_commands_free(d.commands);
    flag_free();
    return rc != 0;
}
