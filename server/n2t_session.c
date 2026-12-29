#include "n2t_session.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct n2t_member {
    n2t_surface surface;
    struct n2t_member *next;
};

static int allocate_id(uint64_t *next, uint32_t *id)
{
    if (*next > UINT32_MAX)
        return -EOVERFLOW;
    if (!*next)
        *next = 1;
    *id = (uint32_t)(*next)++;
    return 0;
}

n2t_session *n2t_session_find_by_id(const n2t_session_store *store, uint32_t id)
{
    for (n2t_session *s = store ? store->sessions : NULL; s; s = s->next)
        if (s->session_id == id)
            return s;
    return NULL;
}

n2t_session *n2t_session_find_by_name(const n2t_session_store *store, const char *name)
{
    if (!store || !name || !*name)
        return NULL;
    for (n2t_session *s = store->sessions; s; s = s->next)
        if (!s->managed && s->name && !strcmp(name, s->name))
            return s;
    return NULL;
}

int n2t_session_store_create(n2t_session_store *store, const char *name, n2t_session **out)
{
    if (!store || !out)
        return -EINVAL;
    if (name && strlen(name) > N2T_MAX_PAYLOAD_LEN - 16)
        return -EMSGSIZE;
    if (n2t_session_find_by_name(store, name))
        return -EEXIST;
    n2t_session *s = calloc(1, sizeof *s);
    if (!s)
        return -ENOMEM;
    if (name && *name) {
        s->name = strdup(name);
        if (!s->name) {
            free(s);
            return -ENOMEM;
        }
    }
    int rc = allocate_id(&store->next_session_id, &s->session_id);
    if (rc) {
        free(s->name);
        free(s);
        return rc;
    }
    s->resize_policy = N2T_RESIZE_POLICY_ACTIVE_CLIENT;
    s->store = store;
    s->next = store->sessions;
    store->sessions = s;
    *out = s;
    return 0;
}

size_t n2t_session_store_list(const n2t_session_store *store, n2t_session_info *out,
                              size_t capacity)
{
    size_t count = 0;
    for (n2t_session *s = store ? store->sessions : NULL; s; s = s->next) {
        if (s->managed)
            continue;
        if (out && count < capacity) {
            const char *name = s->name ? s->name : "";
            n2t_session_info info = { .session_id = s->session_id,
                .name = {name, (uint32_t)strlen(name)} };
            for (n2t_attachment *a = s->attachments; a; a = a->next)
                if (!a->surface_id)
                    ++info.clients;
            /* A detached producer can still own surfaces. Zero signals a reusable room. */
            if (!info.clients && s->surfaces)
                info.clients = 1;
            out[count] = info;
        }
        ++count;
    }
    return count;
}

n2t_surface *n2t_session_find_surface(const n2t_session *s, uint32_t id)
{
    for (struct n2t_member *m = s ? s->surfaces : NULL; m; m = m->next)
        if (m->surface.surface_id == id)
            return &m->surface;
    return NULL;
}

size_t n2t_session_surface_ids(const n2t_session *s, uint32_t *out, size_t capacity)
{
    size_t count = 0;
    for (struct n2t_member *m = s ? s->surfaces : NULL; m; m = m->next) {
        if (out && count < capacity)
            out[count] = m->surface.surface_id;
        ++count;
    }
    return count;
}

int n2t_session_add_surface(n2t_session *s, uint32_t owner, const n2t_surface_create *msg,
                            n2t_surface **out)
{
    if (!s || !s->store || !msg || msg->surface_id || !out)
        return -EINVAL;
    struct n2t_member *m = malloc(sizeof *m);
    if (!m)
        return -ENOMEM;
    uint32_t id;
    uint64_t next = s->store->next_surface_id;
    int rc = allocate_id(&next, &id);
    if (!rc)
        rc = n2t_scene_init(&m->surface, id, s->session_id, owner, msg);
    if (rc) {
        free(m);
        return rc;
    }
    s->store->next_surface_id = next;
    m->surface.session_root_id = &s->root_surface_id;
    m->next = s->surfaces;
    s->surfaces = m;
    if (!s->root_surface_id)
        s->root_surface_id = id;
    *out = &m->surface;
    return 0;
}

/* A zero filter matches every client or every surface, respectively. */
static bool drop_attachments(n2t_session *s, uint32_t client, uint32_t surface)
{
    bool found = false;
    n2t_attachment **it = &s->attachments;
    while (*it) {
        n2t_attachment *a = *it;
        if ((!client || a->attached_client_id == client) &&
            (!surface || a->surface_id == surface)) {
            *it = a->next;
            free(a);
            found = true;
        } else {
            it = &a->next;
        }
    }
    return found;
}

int n2t_session_remove_surface(n2t_session *s, uint32_t id)
{
    if (!s || !id)
        return -EINVAL;
    struct n2t_member **it = &s->surfaces;
    while (*it && (*it)->surface.surface_id != id)
        it = &(*it)->next;
    if (!*it)
        return -ENOENT;
    struct n2t_member *m = *it;
    *it = m->next;
    drop_attachments(s, 0, id);
    n2t_scene_destroy(&m->surface);
    free(m);
    if (s->root_surface_id == id) {
        s->root_surface_id = 0;
        for (m = s->surfaces; m; m = m->next)
            if (!m->surface.parent)
                s->root_surface_id = m->surface.surface_id;
    }
    return 0;
}

int n2t_session_destroy(n2t_session_store *store, uint32_t id)
{
    if (!store || !id)
        return -EINVAL;
    n2t_session **it = &store->sessions;
    while (*it && (*it)->session_id != id)
        it = &(*it)->next;
    if (!*it)
        return -ENOENT;
    n2t_session *s = *it;
    *it = s->next;
    drop_attachments(s, 0, 0);
    while (s->surfaces) {
        struct n2t_member *m = s->surfaces;
        s->surfaces = m->next;
        n2t_scene_destroy(&m->surface);
        free(m);
    }
    free(s->name);
    free(s);
    return 0;
}

void n2t_session_store_destroy(n2t_session_store *store)
{
    while (store && store->sessions)
        n2t_session_destroy(store, store->sessions->session_id);
}

int n2t_session_set_policy(n2t_session *s, const n2t_share_policy *p, uint32_t w, uint32_t h)
{
    if (!s || !p || p->read_only > 1 || p->resize_policy > N2T_RESIZE_POLICY_FIXED_SCALED ||
        (p->resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED && (!w || !h)))
        return -EINVAL;
    s->default_read_only = p->read_only;
    s->resize_policy = p->resize_policy;
    s->fixed_w = w;
    s->fixed_h = h;
    return 0;
}

n2t_attachment *n2t_session_attachment(const n2t_session *s, uint32_t client, uint32_t surface)
{
    for (n2t_attachment *a = s ? s->attachments : NULL; a; a = a->next)
        if (a->attached_client_id == client && a->surface_id == surface)
            return a;
    return NULL;
}

static int attach(n2t_session *s, uint32_t client, uint32_t surface, uint8_t role, bool ro)
{
    if (n2t_session_attachment(s, client, surface))
        return -EEXIST;
    n2t_attachment *a = calloc(1, sizeof *a);
    if (!a)
        return -ENOMEM;
    a->attached_client_id = client;
    a->surface_id = surface;
    a->role = role;
    a->read_only = ro;
    a->max_in_flight = 1;
    a->viewport.scale = 1;
    a->next = s->attachments;
    s->attachments = a;
    return 0;
}

int n2t_session_attach_client(n2t_session *s, uint32_t client, uint8_t role, bool read_only)
{
    if (!s || !client || role < N2T_CLIENT_ROLE_PLUGIN || role > N2T_CLIENT_ROLE_ADMIN)
        return -EINVAL;
    return attach(s, client, 0, role,
                  read_only || s->default_read_only || role == N2T_CLIENT_ROLE_SPECTATOR);
}

int n2t_session_attach_surface(n2t_session *s, uint32_t client, uint32_t surface)
{
    if (!s || !client || !surface)
        return -EINVAL;
    n2t_attachment *a = n2t_session_attachment(s, client, 0);
    if (!a || !n2t_session_find_surface(s, surface))
        return -ENOENT;
    return attach(s, client, surface, a->role, a->read_only);
}

int n2t_session_detach_client(n2t_session *s, uint32_t client, uint32_t surface)
{
    if (!s || !client)
        return -EINVAL;
    return drop_attachments(s, client, surface) ? 0 : -ENOENT;
}

static bool can_resize(const n2t_attachment *a)
{
    return !a->read_only && a->role != N2T_CLIENT_ROLE_SPECTATOR;
}

int n2t_attachment_resize(n2t_attachment *a, const n2t_resize_event *v)
{
    if (!a || !v || !v->width || !v->height || !isfinite(v->scale) || v->scale <= 0)
        return -EINVAL;
    if (!can_resize(a))
        return -EACCES;
    a->viewport = *v;
    return 0;
}

int n2t_attachment_ack(n2t_attachment *a, const n2t_frame_ack *ack)
{
    if (!a || !ack || ack->sequence < a->last_acked_seq)
        return -EINVAL;
    a->last_acked_seq = ack->sequence;
    a->max_in_flight = ack->max_in_flight;
    return 0;
}

const n2t_resize_event *n2t_session_vote(const n2t_session *s, const n2t_attachment *a)
{
    if (s->default_read_only || a->role == N2T_CLIENT_ROLE_PLUGIN || !can_resize(a))
        return NULL;
    if (!a->viewport.width)
        a = n2t_session_attachment(s, a->attached_client_id, 0);
    return a && can_resize(a) && a->viewport.width ? &a->viewport : NULL;
}

int n2t_session_effective_viewport(const n2t_session *s, uint32_t surface,
                                   uint32_t active_client, n2t_resize_event *out)
{
    if (!s || !surface || !out)
        return -EINVAL;
    n2t_surface *target = n2t_session_find_surface(s, surface);
    if (!target)
        return -ENOENT;
    n2t_resize_event result = {target->width, target->height, target->scale};
    if (s->resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED) {
        if (!target->parent && s->fixed_w && s->fixed_h) {
            result.width = s->fixed_w;
            result.height = s->fixed_h;
        }
        *out = result;
        return 0;
    }
    bool found = false;
    for (n2t_attachment *a = s->attachments; a; a = a->next) {
        if (a->surface_id != surface)
            continue;
        const n2t_resize_event *vote = n2t_session_vote(s, a);
        if (!vote)
            continue;
        n2t_resize_event v = *vote;
        if (s->resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT) {
            if (a->attached_client_id == active_client) {
                result = v;
                break;
            }
            if (!found)
                result = v;
        } else {
            if (!found || v.width < result.width)
                result.width = v.width;
            if (!found || v.height < result.height)
                result.height = v.height;
            if (!found || v.scale < result.scale)
                result.scale = v.scale;
        }
        found = true;
    }
    *out = result;
    return 0;
}
