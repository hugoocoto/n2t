#define _POSIX_C_SOURCE 200809L
#include "n2t_keys.h"
#include <flag.h>
#include "layout_tree.h"
#include "n2t_client.h"
#include "n2t_prompt.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef n2t_layout_placement Placement;
typedef struct {
    n2t_client *client;
    n2t_layout_node *root;
    n2t_prompt *prompt;
    const char *error;
    n2t_draw_builder draw;
    n2t_theme theme;
    uint32_t session, surface, w, h, focus;
    uint64_t sequence;
    Placement previous[N2T_LAYOUT_LIMIT];
    size_t count;
    uint32_t splits[N2T_LAYOUT_LIMIT];
    size_t split_count;
    Placement trial;
    bool trial_started;
} App;

static bool number(const char *text, uint32_t *value)
{
    if (!text || !*text || text[strspn(text, "0123456789")])
        return false;
    char *end;
    errno = 0;
    unsigned long v = strtoul(text, &end, 10);
    if (errno || *end || v > UINT32_MAX)
        return false;
    *value = (uint32_t)v;
    return true;
}

static const Placement *visible(const Placement *items, size_t count, uint32_t id)
{
    for (size_t i = 0; i < count; i++)
        if (items[i].visible && items[i].surface_id == id)
            return &items[i];
    return NULL;
}

static int embed(App *a, const Placement *p)
{
    n2t_compose_embed m = {p->surface_id, p->x, p->y, p->w, p->h, p->z_order};
    return n2t_client_compose_embed(a->client, a->surface, &m);
}

static int compose(App *a)
{
    Placement next[N2T_LAYOUT_LIMIT];
    size_t count;
    int rc = n2t_layout_solve(a->root, a->w, a->h, next, N2T_LAYOUT_LIMIT, &count);
    if (rc)
        return rc;
    // Embed errors lack a child ID. Isolate each new child between two ordered replies.
    for (size_t i = 0; i < a->split_count; i++) {
        const Placement *p = visible(next, count, a->splits[i]);
        if (!p)
            continue;
        a->trial = *p;
        a->splits[i] = a->splits[--a->split_count];
        rc = n2t_client_ping(a->client, 0);
        if (!rc)
            rc = embed(a, p);
        return rc ? rc : n2t_client_ping(a->client, p->surface_id);
    }
    uint32_t first = 0, added = 0;
    for (size_t i = 0; i < count; i++) {
        const Placement *p = &next[i];
        if (p->surface_id == a->surface) {
            if (!a->prompt)
                return -EINVAL;
            n2t_layout_free(a->root);
            a->root = NULL;
            a->error = "A layout cannot contain its own surface";
            return 0;
        }
        if (!p->visible)
            continue;
        if (!first)
            first = p->surface_id;
        if (!added && !visible(a->previous, a->count, p->surface_id))
            added = p->surface_id;
    }
    if (!visible(next, count, a->focus))
        a->focus = added ? added : first;
    for (size_t i = 0; i < a->count; i++) {
        const Placement *p = &a->previous[i];
        if (p->visible && !visible(next, count, p->surface_id)) {
            rc = n2t_client_compose_remove(a->client, a->surface, p->surface_id);
            if (rc)
                return rc;
        }
    }
    for (size_t i = 0; i < count; i++) {
        const Placement *p = &next[i];
        if (!p->visible)
            continue;
        const Placement *old = visible(a->previous, a->count, p->surface_id);
        if (old && old->x == p->x && old->y == p->y && old->w == p->w && old->h == p->h &&
            old->z_order == p->z_order)
            continue;
        rc = embed(a, p);
        if (rc)
            return rc;
    }
    memcpy(a->previous, next, count * sizeof *next);
    a->count = count;
    // Embeds have no success reply. The list reply follows all errors for this batch.
    if (a->prompt && a->root)
        return n2t_client_session_list(a->client);
    return 0;
}

static int refresh(App *a)
{
    if (a->trial.surface_id || (a->prompt && a->root && a->count))
        return 0;
    int rc = compose(a);
    if (rc || a->trial.surface_id || (a->prompt && a->root))
        return rc;
    n2t_draw_builder_reset(&a->draw);
    if (a->prompt)
        rc = n2t_prompt_draw(a->prompt, &a->draw, a->w, a->h,
                             "Layout spec, e.g. (hsplit 0.5 (leaf 1) (leaf 2))", a->error);
    else
        rc = n2t_layout_render_chrome(a->root, a->focus, a->w, a->h, &a->theme, &a->draw);
    if (!rc)
        rc = n2t_client_send_draw_list(a->client, a->surface, &a->draw);
    if (!rc)
        rc = n2t_client_frame_commit(a->client, a->surface, ++a->sequence);
    return rc;
}

static bool focus_dir(App *a, char direction)
{
    uint32_t id = n2t_layout_focus_dir(a->previous, a->count, a->focus, direction);
    if (id == a->focus)
        return false;
    a->focus = id;
    return true;
}

static bool topic(n2t_string s, const char *name)
{
    return s.len == strlen(name) && !memcmp(s.data, name, s.len);
}

static bool command(App *a, const n2t_event_publish *event)
{
    char buf[128];
    size_t len = event->payload.len;
    if (!len || len >= sizeof buf || memchr(event->payload.data, 0, len))
        return false;
    memcpy(buf, event->payload.data, len);
    buf[len] = 0;
    const char *space = " \t\r\n";
    char *state = NULL, *arg = strtok_r(buf, space, &state);
    if (!arg)
        return false;
    char *second = strtok_r(NULL, space, &state);
    uint32_t value;
    if (topic(event->topic, "layout.split")) {
        n2t_layout_kind kind;
        if (!strcmp(arg, "h") || !strcmp(arg, "hsplit"))
            kind = N2T_NODE_HSPLIT;
        else if (!strcmp(arg, "v") || !strcmp(arg, "vsplit"))
            kind = N2T_NODE_VSPLIT;
        else
            return false;
        if (!number(second, &value) || value == a->surface)
            return false;
        char *ratio = strtok_r(NULL, space, &state);
        float r = 0.5f;
        if (ratio) {
            char *end;
            r = strtof(ratio, &end);
            if (*end || strtok_r(NULL, space, &state))
                return false;
        }
        if (n2t_layout_split(a->root, a->focus, kind, r, value))
            return false;
        a->splits[a->split_count++] = value;
        return true;
    }
    if (second)
        return false;
    if (topic(event->topic, "layout.tab"))
        return number(arg, &value) && !n2t_layout_select_tab(a->root, a->focus, value);
    if (topic(event->topic, "layout.focus")) {
        if (!arg[1] && strchr("hjkl", *arg))
            return focus_dir(a, *arg);
        if (number(arg, &value) && visible(a->previous, a->count, value)) {
            a->focus = value;
            return true;
        }
    }
    return false;
}

static bool keypress(App *a, const n2t_key_event *key)
{
    if (key->action == N2T_KEY_ACTION_RELEASE)
        return false;
    uint32_t code = key->hid_usage;
    switch (n2t_lookup(layout_keys, code >= 30 && code <= 38 ? 30 : code)) {
    case CMD_NUMBER: return !n2t_layout_select_tab(a->root, a->focus, code - 30);
    case CMD_LEFT: return focus_dir(a, 'h');
    case CMD_DOWN: return focus_dir(a, 'j');
    case CMD_UP: return focus_dir(a, 'k');
    case CMD_RIGHT: return focus_dir(a, 'l');
    default: return false;
    }
}

static int handle(App *a, n2t_header hdr, const uint8_t *data, size_t len)
{
    if (hdr.opcode == N2T_OP_ERROR) {
        n2t_error e;
        if (n2t_decode_error(&e, data, len) != (int)len)
            return -EPROTO;
        // Rollback also removes children whose embed failed.
        if (a->prompt && e.failed_opcode == N2T_OP_COMPOSE_REMOVE && e.code == -ENOENT)
            return 0;
        fprintf(stderr, "server rejected %s (%d)\n", n2t_opcode_name(e.failed_opcode), e.code);
        if (e.failed_opcode == N2T_OP_COMPOSE_EMBED &&
            (e.code == -EACCES || e.code == -EBUSY || e.code == -ENOENT)) {
            if (a->trial_started)
                a->trial.visible = false;
            else if (a->prompt && a->count)
                a->error = "Cannot embed surface. Check surface IDs and try again";
            else
                return -EPROTO;
            return 0;
        }
        return -EPROTO;
    }
    if (a->trial.surface_id && hdr.opcode == N2T_OP_PONG) {
        n2t_pong pong;
        if (hdr.target_id || n2t_decode_pong(&pong, data, len) != (int)len ||
            pong.nonce != (a->trial_started ? a->trial.surface_id : 0))
            return -EPROTO;
        if (!a->trial_started) {
            a->trial_started = true;
            return 0;
        }
        a->trial_started = false;
        if (a->trial.visible) {
            size_t i = 0;
            while (i < a->count && a->previous[i].surface_id != a->trial.surface_id)
                i++;
            if (i == N2T_LAYOUT_LIMIT)
                return -ENOSPC;
            if (i == a->count)
                a->count++;
            a->previous[i] = a->trial;
        } else {
            int rc = n2t_layout_close_leaf(&a->root, a->trial.surface_id);
            if (rc)
                return rc;
        }
        a->trial = (Placement){0};
        return refresh(a);
    }
    if (a->prompt && a->count && hdr.opcode == N2T_OP_SESSION_LIST_REPLY) {
        n2t_session_list_reply reply;
        if (hdr.target_id || n2t_decode_session_list_reply(&reply, data, len) != (int)len)
            return -EPROTO;
        if (a->error) {
            n2t_layout_free(a->root);
            a->root = NULL;
        } else {
            a->prompt = NULL;
        }
        return refresh(a);
    }
    if (!a->surface) {
        if (hdr.opcode != N2T_OP_SURFACE_CREATE || hdr.target_id != a->session)
            return 0;
        n2t_surface_create created;
        if (n2t_decode_surface_create(&created, data, len) != (int)len || !created.surface_id)
            return -EPROTO;
        a->surface = created.surface_id;
        a->w = created.width;
        a->h = created.height;
        fprintf(stderr, "n2t-layout surface %u\n", a->surface);
        return refresh(a);
    }
    if (!a->prompt && hdr.opcode == N2T_OP_EVENT_PUBLISH && hdr.target_id == a->session) {
        n2t_event_publish event;
        if (n2t_decode_event_publish(&event, data, len) != (int)len)
            return -EPROTO;
        return command(a, &event) ? refresh(a) : 0;
    }
    if (hdr.target_id != a->surface)
        return 0;
    if (a->prompt && (hdr.opcode == N2T_OP_TEXT_INPUT || hdr.opcode == N2T_OP_KEY_EVENT)) {
        if (a->count)
            return 0;
        int rc = n2t_prompt_event(a->prompt, hdr, data, len);
        if (rc <= 0)
            return rc;
        if (rc == N2T_PROMPT_CANCEL) {
            rc = n2t_client_surface_destroy(a->client, a->surface);
            if (!rc)
                rc = n2t_client_flush(a->client, 1000);
            return rc ? rc : 1;
        }
        a->error = NULL;
        if (rc == N2T_PROMPT_SUBMIT) {
            rc = n2t_layout_parse(a->prompt->value, &a->root);
            if (rc == -ENOMEM)
                return rc;
            if (rc)
                a->error = "Invalid layout spec";
        }
        return refresh(a);
    }
    switch (hdr.opcode) {
    case N2T_OP_SURFACE_DESTROY:
        return 1;
    case N2T_OP_RESIZE_EVENT: {
        n2t_resize_event e;
        if (n2t_decode_resize_event(&e, data, len) != (int)len)
            return -EPROTO;
        a->w = e.width;
        a->h = e.height;
        break;
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        n2t_surface_configure e;
        if (n2t_decode_surface_configure(&e, data, len) != (int)len)
            return -EPROTO;
        a->w = e.width;
        a->h = e.height;
        break;
    }
    case N2T_OP_KEY_EVENT: {
        n2t_key_event e;
        if (n2t_decode_key_event(&e, data, len) != (int)len)
            return -EPROTO;
        if (!keypress(a, &e))
            return 0;
        break;
    }
    default:
        return 0;
    }
    return refresh(a);
}

static int run(App *a, const char *uri)
{
    a->client = n2t_client_connect_uri(uri, NULL);
    if (!a->client)
        return -errno;
    uint64_t required = N2T_CAP_DRAW_LIST | N2T_CAP_COMPOSE;
    int rc = n2t_client_handshake(a->client, N2T_CLIENT_ROLE_PLUGIN,
                                  required | N2T_CAP_PUBSUB, "n2t-layout");
    if (rc)
        return rc;
    uint64_t granted = n2t_client_get_info(a->client)->caps;
    if ((granted & required) != required)
        return -ENOTSUP;
    rc = n2t_client_session_attach(a->client, a->session, false);
    if (granted & N2T_CAP_PUBSUB) {
        const char *topics[] = {"layout.split", "layout.tab", "layout.focus"};
        for (size_t i = 0; !rc && i < sizeof topics / sizeof *topics; i++)
            rc = n2t_client_event_subscribe(a->client, a->session, topics[i]);
    }
    if (!rc)
        rc = n2t_client_surface_create(a->client, a->session, a->w, a->h, 1);
    while (!rc) {
        int ready = n2t_client_step(a->client, -1);
        if (ready < 0)
            return ready;
        n2t_header hdr;
        const uint8_t *data;
        size_t len;
        int fd;
        while (n2t_client_poll_frame(a->client, &hdr, &data, &len, &fd) > 0) {
            if (fd >= 0)
                close(fd);
            rc = handle(a, hdr, data, len);
            if (rc)
                break;
        }
    }
    return rc;
}

int main(int argc, char **argv)
{
    const char *uri, *session, *spec, *width, *height;
    flag_program(.help = "Compose existing surfaces. Keys h/j/k/l move focus, 1-9 select tabs. "
                         "Publish layout.split 'h|v ID [ratio]', layout.tab 'index' (zero-based), "
                         "or layout.focus 'h|j|k|l|ID'.");
    flag_add(&uri, "--connect", .nargs = 1, .required = 1, .help = "server URI");
    flag_add(&session, "--session", .nargs = 1, .required = 1, .help = "session ID");
    flag_add(&spec, "--spec", .nargs = 1,
             .help = "layout, e.g. (hsplit 0.5 (leaf 1) (leaf 2)), prompts if omitted");
    flag_add(&width, "--width", .nargs = 1, .defaults = "1024", .help = "width in pixels");
    flag_add(&height, "--height", .nargs = 1, .defaults = "768", .help = "height in pixels");
    App a = {.theme = n2t_theme_env()};
    if (flag_parse(&argc, &argv) || argc != 1 || !number(session, &a.session) || !a.session ||
        !number(width, &a.w) || !a.w || a.w > INT32_MAX || !number(height, &a.h) || !a.h ||
        a.h > INT32_MAX || (spec && n2t_layout_parse(spec, &a.root))) {
        fprintf(stderr, "invalid arguments or layout (see --help)\n");
        flag_free();
        return 2;
    }
    n2t_prompt prompt = {0};
    if (!spec)
        a.prompt = &prompt;
    signal(SIGPIPE, SIG_IGN);
    int rc = n2t_draw_builder_init(&a.draw);
    if (!rc)
        rc = run(&a, uri);
    if (rc < 0)
        fprintf(stderr, "n2t-layout: %s\n", strerror(-rc));
    if (a.client)
        n2t_client_destroy(a.client);
    n2t_draw_builder_free(&a.draw);
    n2t_layout_free(a.root);
    flag_free();
    return rc < 0;
}
