#include "n2t_sharing.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct n2t_sharing_client {
    struct n2t_sharing_client *next;
    uint32_t id;
    uint32_t focused_surface_id;
    enum n2t_client_role role;
    int read_only;
    int clipboard_read;
} client;

typedef struct attachment {
    struct attachment *next;
    client *viewer;
    n2t_cursor_presence cursor;
} attachment;

typedef struct n2t_sharing_surface {
    struct n2t_sharing_surface *next;
    uint32_t id;
    uint32_t active_viewer_id;
    int read_only;
    attachment *members;
} surface;

void n2t_sharing_init(n2t_sharing_state *state)
{
    *state = (n2t_sharing_state){0};
}

static client *find_client(const n2t_sharing_state *state, uint32_t id)
{
    for (client *c = state->clients; c; c = c->next)
        if (c->id == id)
            return c;
    return NULL;
}

static surface *find_surface(const n2t_sharing_state *state, uint32_t id)
{
    for (surface *s = state->surfaces; s; s = s->next)
        if (s->id == id)
            return s;
    return NULL;
}

static surface *ensure_surface(n2t_sharing_state *state, uint32_t id)
{
    surface *s = find_surface(state, id);
    if (!s) {
        s = calloc(1, sizeof(*s));
        if (!s)
            return NULL;
        s->id = id;
        s->next = state->surfaces;
        state->surfaces = s;
    }
    return s;
}

static attachment **member_link(surface *s, uint32_t id)
{
    attachment **link = &s->members;
    while (*link && (*link)->viewer->id != id)
        link = &(*link)->next;
    return link;
}

static attachment *member(surface *s, uint32_t id)
{
    return s ? *member_link(s, id) : NULL;
}

int n2t_sharing_set_client(n2t_sharing_state *state, uint32_t id,
                           enum n2t_client_role role, int read_only, int clipboard_read)
{
    if (!id || (role != N2T_CLIENT_ROLE_VIEWER && role != N2T_CLIENT_ROLE_SPECTATOR))
        return -EINVAL;
    client *c = find_client(state, id);
    if (!c) {
        c = calloc(1, sizeof(*c));
        if (!c)
            return -ENOMEM;
        c->id = id;
        c->next = state->clients;
        state->clients = c;
    }
    c->role = role;
    c->read_only = read_only || role == N2T_CLIENT_ROLE_SPECTATOR;
    c->clipboard_read = !!clipboard_read;
    if (role == N2T_CLIENT_ROLE_SPECTATOR && c->focused_surface_id)
        return n2t_sharing_set_focus(state, c->focused_surface_id, id, 0);
    return 0;
}

int n2t_sharing_set_surface_read_only(n2t_sharing_state *state, uint32_t sid, int read_only)
{
    if (!sid)
        return -EINVAL;
    surface *s = ensure_surface(state, sid);
    if (!s)
        return -ENOMEM;
    s->read_only = !!read_only;
    return 0;
}

int n2t_sharing_attach(n2t_sharing_state *state, uint32_t sid, uint32_t id)
{
    if (!sid)
        return -EINVAL;
    client *c = find_client(state, id);
    if (!c)
        return -ENOENT;
    surface *previous_head = state->surfaces;
    surface *s = ensure_surface(state, sid);
    if (!s)
        return -ENOMEM;
    if (member(s, id))
        return 0;
    attachment *a = calloc(1, sizeof(*a));
    if (!a) {
        /* ensure_surface prepends only newly created surfaces. */
        if (state->surfaces != previous_head) {
            state->surfaces = previous_head;
            free(s);
        }
        return -ENOMEM;
    }
    a->viewer = c;
    a->cursor.client_id = id;
    a->next = s->members;
    s->members = a;

    if (state->on_presence)
        for (attachment *p = a->next; p; p = p->next)
            if (p->cursor.visible)
                state->on_presence(state->context, sid, id, &p->cursor);
    return 0;
}

int n2t_sharing_can_send_input(const n2t_sharing_state *state, uint32_t sid, uint32_t id)
{
    surface *s = find_surface(state, sid);
    attachment *a = member(s, id);
    return a && !s->read_only && !a->viewer->read_only;
}

int n2t_sharing_can_read_clipboard(const n2t_sharing_state *state, uint32_t sid, uint32_t id)
{
    attachment *a = member(find_surface(state, sid), id);
    return a && a->viewer->clipboard_read;
}

int n2t_sharing_can_push_clipboard(const n2t_sharing_state *state, uint32_t sid, uint32_t id)
{
    surface *s = find_surface(state, sid);
    if (!s || s->read_only)
        return 0;
    /* A producer SET carries no viewer ID and can arrive long after the input. */
    int allowed = 0;
    for (attachment *a = s->members; a; a = a->next) {
        client *c = a->viewer;
        if (c->focused_surface_id != sid || c->read_only)
            continue;
        if (c->id != id)
            return 0;
        allowed = c->clipboard_read;
    }
    return allowed;
}

int n2t_sharing_clipboard_set(n2t_sharing_state *state, uint32_t sid, uint32_t id,
                              const n2t_clipboard_set *msg)
{
    if (!n2t_sharing_can_send_input(state, sid, id))
        return -EACCES;
    if (!msg || !msg->mime.len || !msg->mime.data || (msg->data.len && !msg->data.data))
        return -EINVAL;
    /* Include both length prefixes in the payload budget. */
    uint64_t len = (uint64_t)msg->mime.len + msg->data.len;
    if (len + 8 > N2T_MAX_PAYLOAD_LEN)
        return -EMSGSIZE;
    char *buf = malloc((size_t)len);
    if (!buf)
        return -ENOMEM;
    memcpy(buf, msg->mime.data, msg->mime.len);
    uint8_t *data = (uint8_t *)buf + msg->mime.len;
    if (msg->data.len)
        memcpy(data, msg->data.data, msg->data.len);
    free((void *)state->clipboard.mime.data);
    state->clipboard = (n2t_clipboard_data){
        .mime = {buf, msg->mime.len}, .data = {data, msg->data.len}
    };
    return 0;
}

int n2t_sharing_clipboard_get(const n2t_sharing_state *state, uint32_t sid, uint32_t id,
                              const n2t_clipboard_get *msg, n2t_clipboard_data *reply)
{
    if (!reply)
        return -EINVAL;
    *reply = (n2t_clipboard_data){0};
    if (!n2t_sharing_can_read_clipboard(state, sid, id))
        return -EACCES;
    if (!msg || !msg->mime.len || !msg->mime.data)
        return -EINVAL;
    n2t_string mime = state->clipboard.mime;
    if (mime.len != msg->mime.len || memcmp(mime.data, msg->mime.data, mime.len))
        return -ENOENT;
    *reply = state->clipboard;
    return 0;
}

uint32_t n2t_sharing_focused_surface(const n2t_sharing_state *state, uint32_t id)
{
    client *c = find_client(state, id);
    return c ? c->focused_surface_id : 0;
}

uint32_t n2t_sharing_active_viewer(const n2t_sharing_state *state, uint32_t sid)
{
    surface *s = find_surface(state, sid);
    return s ? s->active_viewer_id : 0;
}

static void refresh_focus(n2t_sharing_state *state, surface *s)
{
    int was_focused = s->active_viewer_id != 0;
    s->active_viewer_id = 0;
    for (attachment *a = s->members; a; a = a->next) {
        if (a->viewer->focused_surface_id == s->id) {
            s->active_viewer_id = a->viewer->id;
            break;
        }
    }
    n2t_focus_event event = {.focused = s->active_viewer_id != 0};
    if (state->on_focus && was_focused != event.focused)
        state->on_focus(state->context, s->id, &event);
}

int n2t_sharing_set_focus(n2t_sharing_state *state, uint32_t sid, uint32_t id, int focused)
{
    surface *s = find_surface(state, sid);
    if (!s)
        return -ENOENT;
    attachment **link = member_link(s, id);
    attachment *a = *link;
    if (!a)
        return -ENOENT;
    client *c = a->viewer;
    if (focused && c->role == N2T_CLIENT_ROLE_SPECTATOR)
        return -EACCES;
    if ((c->focused_surface_id == sid) == !!focused)
        return 0;
    if (c->focused_surface_id) {
        surface *old = find_surface(state, c->focused_surface_id);
        c->focused_surface_id = 0;
        refresh_focus(state, old);
    }
    if (focused) {
        /* Keep focus recency in list order for deterministic fallback. */
        *link = a->next;
        a->next = s->members;
        s->members = a;
        c->focused_surface_id = sid;
        refresh_focus(state, s);
    }
    return 0;
}

static void broadcast(n2t_sharing_state *state, surface *s, const attachment *source)
{
    if (!state->on_presence)
        return;
    for (attachment *a = s->members; a; a = a->next)
        if (a != source)
            state->on_presence(state->context, s->id, a->viewer->id, &source->cursor);
}

int n2t_sharing_update_presence(n2t_sharing_state *state, uint32_t sid, uint32_t id,
                                float x, float y, uint32_t color, int visible)
{
    surface *s = find_surface(state, sid);
    attachment *a = member(s, id);
    if (!a)
        return -ENOENT;
    if (!isfinite(x) || !isfinite(y))
        return -EINVAL;
    n2t_cursor_presence *p = &a->cursor;
    if (p->visible == !!visible && p->x == x && p->y == y && p->color == color)
        return 0;
    int notify = p->visible || visible;
    p->x = x;
    p->y = y;
    p->color = color;
    p->visible = !!visible;
    if (notify)
        broadcast(state, s, a);
    return 0;
}

const n2t_cursor_presence *n2t_sharing_get_presence(const n2t_sharing_state *state,
                                                    uint32_t sid, uint32_t id)
{
    attachment *a = member(find_surface(state, sid), id);
    return a ? &a->cursor : NULL;
}

static void detach_member(n2t_sharing_state *state, surface *s, attachment **link)
{
    attachment *a = *link;
    *link = a->next;
    if (a->viewer->focused_surface_id == s->id) {
        a->viewer->focused_surface_id = 0;
        refresh_focus(state, s);
    }
    if (a->cursor.visible) {
        a->cursor.visible = 0;
        broadcast(state, s, a);
    }
    free(a);
}

void n2t_sharing_detach(n2t_sharing_state *state, uint32_t sid, uint32_t id)
{
    surface *s = find_surface(state, sid);
    if (s) {
        attachment **link = member_link(s, id);
        if (*link)
            detach_member(state, s, link);
    }
}

void n2t_sharing_remove_client(n2t_sharing_state *state, uint32_t id)
{
    client **link = &state->clients;
    while (*link && (*link)->id != id)
        link = &(*link)->next;
    if (!*link)
        return;
    for (surface *s = state->surfaces; s; s = s->next) {
        attachment **a = member_link(s, id);
        if (*a)
            detach_member(state, s, a);
    }
    client *old = *link;
    *link = old->next;
    free(old);
}

void n2t_sharing_remove_surface(n2t_sharing_state *state, uint32_t sid)
{
    surface **link = &state->surfaces;
    while (*link && (*link)->id != sid)
        link = &(*link)->next;
    surface *s = *link;
    if (!s)
        return;
    while (s->members)
        detach_member(state, s, &s->members);
    *link = s->next;
    free(s);
}

void n2t_sharing_free(n2t_sharing_state *state)
{
    state->on_focus = NULL;
    state->on_presence = NULL;
    while (state->surfaces)
        n2t_sharing_remove_surface(state, state->surfaces->id);
    while (state->clients)
        n2t_sharing_remove_client(state, state->clients->id);
    free((void *)state->clipboard.mime.data);
    n2t_sharing_init(state);
}
