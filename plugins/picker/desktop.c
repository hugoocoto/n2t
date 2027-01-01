#define _GNU_SOURCE
#include "desktop.h"
#include "remote.h"
#include "n2t_fd_internal.h"
#include "../tabs/tabs_core.h"
#include "n2t_client.h"
#include "n2t_sandbox.h"
#include "n2t_ui.h"
#include "n2t_io_internal.h"
#include <math.h>
#include "../tabs/launch_defaults.h"
#include <errno.h>
#ifndef EREMOTEIO
#define EREMOTEIO EREMOTE
#endif
#include <poll.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    uint32_t session;
    uint8_t uuid[16], token[24];
} binding;

typedef struct {
    n2t_client *manager, *producer;
    uint32_t request, surface, room;
    int leases;
    bool watching, stale, switching, catalog, attaching;
    tabs_state *tabs;
    picker_root *roots;
    uint32_t width, height;
    uint64_t generation, caps, prompt_frame, presented;
    n2t_desktop_event state, original;
    uint8_t *snapshot, *saved;
    n2t_management_reply reply;
    binding previews[OVERVIEW_CARDS], chosen;
    bool tap_to_open;
    int64_t last_click_ms;
    float last_click_x, last_click_y;
    picker_ui ui;
    picker_search search;
    n2t_ui prompt;
    char error[256];
} desktop;

static n2t_string str(const char *s)
{
    return (n2t_string){s, strlen(s)};
}

static int receive(n2t_client *c, n2t_header *h, const uint8_t **data, size_t *len, int timeout)
{
    int rc = n2t_client_step(c, timeout);
    if (rc <= 0) return rc ? rc : -ETIMEDOUT;
    int fd;
    if (n2t_client_poll_frame(c, h, data, len, &fd) != 1) return -EPROTO;
    if (fd >= 0) {
        close(fd);
        return -EPROTO;
    }
    return 0;
}

static row *session_row(picker_ui *p, uint32_t session, const uint8_t *uuid)
{
    for (size_t i = 0; i < p->count; i++)
        if (p->rows[i].session == session && !memcmp(p->rows[i].uuid, uuid, 16))
            return &p->rows[i];
    return NULL;
}

static void activity(desktop *d, uint32_t session, n2t_event_publish event)
{
    if (event.topic.len != sizeof N2T_ACTIVITY_TOPIC - 1 ||
        memcmp(event.topic.data, N2T_ACTIVITY_TOPIC, event.topic.len) ||
        event.payload.len != 17 || event.payload.data[16] > N2T_ACTIVITY_ERROR)
        return;
    picker_ui *p = &d->ui;
    row *r = session_row(p, session, event.payload.data);
    if (!r || r->activity == event.payload.data[16]) return;
    bool was_visible = n2t_needs_attention(r->activity);
    r->activity = event.payload.data[16];
    p->changed = true;
    if (p->attention_only && was_visible != n2t_needs_attention(r->activity))
        picker_rematch(p);
}

/* One outstanding manager request. Source and geometry snapshots may precede any reply. */
static int reply(desktop *d, int rc, unsigned opcode)
{
    while (!rc) {
        n2t_header h;
        const uint8_t *data;
        size_t len;
        rc = receive(d->manager, &h, &data, &len, 15000);
        if (rc) return rc;
        if (h.opcode == N2T_OP_DESKTOP_EVENT) {
            uint8_t *copy = malloc(len);
            if (!copy) return -ENOMEM;
            memcpy(copy, data, len);
            n2t_desktop_event state;
            if (n2t_decode_desktop_event(&state, copy, len) != (int)len || state.width > INT_MAX ||
                state.height > INT_MAX || state.stack.len > 256 * 77) {
                free(copy);
                return -EPROTO;
            }
            free(d->snapshot);
            d->snapshot = copy;
            if (state.width != d->state.width || state.height != d->state.height) {
                d->prompt_frame = 0;
                d->width = state.width;
                d->height = state.height;
                d->ui.changed = true;
            }
            d->state = state;
            if (state.read_only && !d->ui.read_only) {
                d->ui.read_only = true;
                d->ui.pair_pressed = false;
                d->ui.changed = true;
            }
            if (!opcode || opcode == h.opcode) return 0;
            continue;
        }
        if (h.opcode == N2T_OP_EVENT_PUBLISH) {
            n2t_event_publish event;
            if (n2t_decode_event_publish(&event, data, len) != (int)len) return -EPROTO;
            activity(d, h.target_id, event);
            if (!opcode) return 0;
            continue;
        }
        if (h.opcode == N2T_OP_SESSION_EVENT) {
            d->stale = true;
            if (!opcode) return 0;
            continue;
        }
        if (h.opcode == N2T_OP_DESKTOP_RESULT && opcode == h.opcode) return 0;
        if (n2t_client_decode_management(&d->reply, &h, data, len)) return -EPROTO;
        if (h.opcode == N2T_OP_MGMT_ERROR) {
            n2t_mgmt_error e = d->reply.mgmt_error;
            snprintf(d->error, sizeof d->error, "Server rejected %s (%u)",
                     n2t_opcode_name(e.failed_opcode), e.code);
            if (e.code == N2T_MGMT_CODE_CATALOG_CHANGED) return -ESTALE;
            return e.code == N2T_MGMT_CODE_CONFLICT ? -EAGAIN : -EREMOTEIO;
        }
        return h.opcode == opcode ? 0 : -EPROTO;
    }
    return rc;
}

static bool source(desktop *d, uint32_t session, const uint8_t *uuid, uint32_t surface,
                   n2t_desktop_source *s)
{
    n2t_bytes b = d->state.sources;
    while (b.len) {
        int n = n2t_decode_desktop_source(s, b.data, b.len);
        if (n <= 0 || s->launch_id.len != 16) return false;
        if (!s->parent_id && s->session_id == session && (!surface || surface == s->surface_id) &&
            (!uuid || !memcmp(uuid, s->launch_id.data, 16)))
            return true;
        b.data += n;
        b.len -= n;
    }
    return false;
}

static tabs_id tab_id(uint32_t session, const uint8_t *uuid)
{
    tabs_id id = {.session = session};
    memcpy(id.launch, uuid, sizeof id.launch);
    return id;
}

static int sessions(desktop *d, picker_ui *p)
{
    bool grouped = p->overview || p->tree;
    bool watch = grouped && !d->watching && (d->caps & N2T_CAP_SESSION_WATCH);
    int rc = watch ? n2t_client_session_watch(d->manager, &(n2t_session_watch){++d->request, 1})
                   : n2t_client_session_list_managed(d->manager,
                                                     &(n2t_session_list_managed){++d->request});
    rc = reply(d, rc, N2T_OP_SESSION_SNAPSHOT);
    if (rc) return rc;
    d->watching |= watch;
    d->stale = false;
    n2t_bytes rows = d->reply.session_snapshot.sessions;
    tabs_state *tabs = d->tabs;
    if (tabs && (!tabs_load(d->leases, d->state.desktop_id, tabs) || !tabs_snapshot(tabs, rows)))
        return -EPROTO;
    const char *groups[] = {"This window", "Session 1", "Other tabs"};
    for (int group = 0; group < (grouped && !tabs ? 3 : 1); group++) {
        n2t_bytes b = rows;
        while (b.len) {
            n2t_managed_info info;
            int n = n2t_decode_managed_info(&info, b.data, b.len);
            if (n <= 0 || info.launch_id.len != 16) return -EPROTO;
            b.data += n;
            b.len -= n;
            n2t_desktop_source s;
            bool here = source(d, info.session_id, info.launch_id.data, 0, &s);
            const char *title = grouped ? groups[group] : "Running";
            char saved[32];
            size_t index = p->count;
            bool focused = here && s.surface_id == d->original.surface_id;
            if (tabs) {
                tabs_id id = tab_id(info.session_id, info.launch_id.data);
                index = tabs_find(tabs, id);
                if (index == tabs->count) return -EPROTO;
                uint16_t g = tabs->rows[index].member.group;
                snprintf(saved, sizeof saved, "Session %u", g);
                title = !g ? groups[0] : g == TABS_LOOSE ? groups[2] : saved;
                focused = tabs_same(id, tabs->active);
            } else if (grouped && group != (here ? 0 : info.persistent ? 1 : 2))
                continue;
            char key[16], *aliases = NULL, *label = NULL;
            snprintf(key, sizeof key, "%u", info.session_id);
            char *app = strndup(info.plugin_id.data, info.plugin_id.len);
            if (!app) return -ENOMEM;
            if (asprintf(&aliases, "%s %s %s %s", info.persistent ? "Pinned" : "Temporary", app,
                         key, title) < 0 ||
                asprintf(&label, "%.*s%s%s", (int)info.name.len, info.name.data,
                         grouped         ? ""
                         : info.persistent ? "  ·  ◆ "
                                           : "  ·  ",
                         grouped ? "" : app) < 0) {
                free(app);
                free(aliases);
                return -ENOMEM;
            }
            row *r = picker_append(
                p, (const char *[]){
                       key, label, aliases, title, app, focused ? "focused" : "",
                       info.managed && (d->caps & N2T_CAP_SESSION_MANAGE) ? "" : "read-only"});
            free(label);
            free(app);
            free(aliases);
            if (!r) return -ENOMEM;
            r->spectator = tabs && tabs->rows[index].member.mode == N2T_VIEW_MODE_SPECTATOR;
            r->match = index;
            r->session = info.session_id;
            r->pinned = info.persistent;
            memcpy(r->uuid, info.launch_id.data, 16);
            if (p->overview) {
                row *old = session_row(&d->ui, r->session, r->uuid);
                if (old) r->activity = old->activity;
            }
        }
    }
    /* Before indexing, match holds the checkpoint position of each live session. */
    for (size_t i = 0; tabs && i < p->count; i++) {
        while (p->rows[i].match != i) {
            row tmp = p->rows[i];
            p->rows[i] = p->rows[tmp.match];
            p->rows[tmp.match] = tmp;
        }
    }
    return 0;
}

static int catalog(desktop *d, picker_ui *p)
{
    n2t_catalog_list q = {0};
    size_t first = p->count;
    do {
        q.request_id = ++d->request;
        int rc = reply(d, n2t_client_catalog_list(d->manager, &q), N2T_OP_CATALOG_REPLY);
        if (rc) return rc;
        n2t_catalog_reply page = d->reply.catalog_reply;
        if ((q.generation && q.generation != page.generation) ||
            (page.next_offset && page.next_offset <= q.offset))
            return -EPROTO;
        q.generation = page.generation;
        q.offset = page.next_offset;
        n2t_bytes b = page.entries;
        while (b.len) {
            n2t_catalog_item item;
            int n = n2t_decode_catalog_item(&item, b.data, b.len);
            if (n <= 0) return -EPROTO;
            size_t i = p->count;
            rc = picker_application(p, item);
            if (rc) return rc;
            if (i < p->count && !strcmp(p->rows[i].value[PROGRAM], "term")) {
                row term = p->rows[i];
                memmove(p->rows + first + 1, p->rows + first, (i - first) * sizeof(row));
                p->rows[first] = term;
            }
            b.data += n;
            b.len -= n;
        }
    } while (q.offset);
    d->generation = q.generation;
    if (!p->folders) return 0;
    if (!p->count) return -ENOENT;
    picker_free(p);
    *p = (picker_ui){.folders = true, .grid = n2t_grid_env()};
    return picker_folders(p, d->roots);
}

static int load(desktop *d)
{
    picker_ui *old = &d->ui;
    picker_ui p = {.grid = n2t_grid_env(),
                   .touch = d->tap_to_open,
                   .offline = d->search.count ? d->search.offline : NULL,
                   .origin = old->origin,
                   .can_pair = old->can_pair,
                   .overview = old->overview,
                   .attention_only = old->attention_only,
                   .tree = old->tree,
                   .running = old->running,
                   .folders = old->folders,
                   .read_only = old->read_only};
    int rc = p.folders ? 0 : sessions(d, &p);
    if (!rc && d->catalog && !p.read_only) rc = catalog(d, &p);
    p.read_only |= old->read_only;
    if (!rc) rc = picker_init(&p, NULL);
    if (!rc && old->core) rc = picker_search_step(&d->search, &p, true);
    if (!rc && p.folders && !p.count && !p.message) p.message = "No permitted folder launches";
    if (rc) {
        picker_free(&p);
        return rc;
    }
    if (old->searching) {
        p.searching = true;
        p.inputs[SEARCH] = old->inputs[SEARCH];
        picker_match(&p);
        picker_select(&p, p.hits ? p.matches[0] : NULL);
    }
    bool replaced = old->core && (old->current || p.current);
    if (old->current) {
        for (size_t i = 0; i < p.hits; i++) {
            row *r = p.matches[i];
            if (strcmp(r->value[KEY], old->current->value[KEY]) ||
                memcmp(r->uuid, old->current->uuid, 16))
                continue;
            picker_select(&p, r);
            replaced = false;
            if (p.groups && !p.read_only && !*r->value[CHOOSER] && (old->renaming || old->confirm) &&
                !strcmp(r->value[LABEL], old->current->value[LABEL]) &&
                (old->confirm != CONFIRM_UNPIN || r->pinned)) {
                p.renaming = old->renaming;
                p.confirm = old->confirm;
                p.focus = old->focus;
                p.inputs[NAME] = old->inputs[NAME];
            }
            break;
        }
    }
    if (d->attaching) p.message = old->message;
    p.frame = old->frame;
    p.guard_frame = replaced || (old->confirm && !p.confirm) || (old->renaming && !p.renaming)
                        ? p.frame + 1 : old->guard_frame;
    picker_free(old);
    *old = p;
    return 0;
}

static int refresh(desktop *d)
{
    int rc = load(d);
    return rc == -ESTALE ? load(d) : rc;
}

static int release(desktop *d, binding *b, unsigned reason)
{
    n2t_session_release q = {.request_id = ++d->request,
                             .session_id = b->session,
                             .launch_id = {b->uuid, 16},
                             .lease = {b->token, 24},
                             .reason = reason};
    return reply(d, n2t_client_session_release(d->manager, &q), N2T_OP_SESSION_RELEASED);
}

static int view_reply(desktop *d, int rc, unsigned mode, binding *b)
{
    rc = reply(d, rc, N2T_OP_SESSION_VIEW_REPLY);
    if (rc) return rc;
    n2t_session_view_reply v = d->reply.session_view_reply;
    n2t_managed_info info;
    if (v.request_id != d->request || v.mode != mode || v.lease.len != 24 ||
        n2t_decode_managed_info(&info, v.row.data, v.row.len) != (int)v.row.len ||
        info.launch_id.len != 16)
        return -EPROTO;
    b->session = info.session_id;
    memcpy(b->uuid, info.launch_id.data, 16);
    memcpy(b->token, v.lease.data, 24);
    return 0;
}

static int acquired(desktop *d, int rc, unsigned mode, binding *b)
{
    binding lease;
    rc = view_reply(d, rc, mode, &lease);
    if (rc) return rc;
    if (mode == N2T_VIEW_MODE_WRITER && d->reply.session_view_reply.ttl_seconds) {
        n2t_session_renew q = {++d->request, lease.session, {lease.uuid, 16}, {lease.token, 24}, mode};
        binding confirmed;
        rc = view_reply(d, n2t_client_session_renew(d->manager, &q), mode, &confirmed);
        /* Only an initial attach conflict can indicate an already-open tab. */
        if (rc) return rc == -EAGAIN ? -EREMOTEIO : rc;
        if (confirmed.session != lease.session || memcmp(confirmed.uuid, lease.uuid, 16) ||
            memcmp(confirmed.token, lease.token, 24))
            return -EPROTO;
    }
    *b = lease;
    return 0;
}

static int attach(desktop *d, row *r, unsigned mode, binding *b)
{
    n2t_session_attach_managed q = {++d->request, r->session, {r->uuid, 16}, mode};
    return acquired(d, n2t_client_session_attach_managed(d->manager, &q), mode, b);
}

static bool matches(binding *b, row *r)
{
    return b->session == r->session && !memcmp(b->uuid, r->uuid, 16);
}

static int append(uint8_t *stack, size_t capacity, size_t *used, n2t_desktop_placement placement)
{
    int n = n2t_encode_desktop_placement(stack + *used, capacity - *used, &placement);
    if (n < 0) return n;
    *used += n;
    return 0;
}

static n2t_desktop_placement place(n2t_desktop_source s, uint32_t id, unsigned mode, box_rect dst,
                                   box_rect clip)
{
    return (n2t_desktop_placement){
        id,     s.session_id, s.launch_id, s.surface_id, s.generation, dst.x, dst.y, dst.w, dst.h,
        clip.x, clip.y,       clip.w,      clip.h,       mode,         1,     1,     0};
}

static box_rect intersect(box_rect a, box_rect b)
{
    int x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    int right = a.x + a.w < b.x + b.w ? a.x + a.w : b.x + b.w;
    int bottom = a.y + a.h < b.y + b.h ? a.y + a.h : b.y + b.h;
    return (box_rect){x, y, right - x, bottom - y};
}

static int layout(desktop *d, bool close_picker)
{
    uint8_t stack[256 * 77];
    for (int attempt = 0; attempt < 8; attempt++) {
        size_t used = 0;
        n2t_desktop_source s;
        n2t_desktop_set_layout q = {.expected_revision = d->state.revision};
        box_rect full = {0, 0, d->state.width, d->state.height};
        bool chosen = close_picker && d->chosen.session && !d->switching;
        bool ro = d->ui.read_only;
        int rc = 0;
        if (close_picker && !chosen) {
            q.focus_on_press = d->original.focus_on_press;
            n2t_bytes b = d->original.stack;
            while (b.len) {
                n2t_desktop_placement a;
                int n = n2t_decode_desktop_placement(&a, b.data, b.len);
                if (n <= 0 || a.launch_id.len != 16) return -EPROTO;
                b.data += n;
                b.len -= n;
                /* A detached writer can still be a live preview until this layout lands. */
                if (d->tabs && a.mode == N2T_VIEW_MODE_WRITER &&
                    tabs_find(d->tabs, tab_id(a.session_id, a.launch_id.data)) >= tabs_window(d->tabs))
                    continue;
                if (!source(d, a.session_id, a.launch_id.data, a.surface_id, &s) ||
                    s.generation != a.generation)
                    continue;
                if (!a.dst_x && !a.dst_y && a.dst_w == d->original.width &&
                    a.dst_h == d->original.height) {
                    a.dst_w = full.w;
                    a.dst_h = full.h;
                    if (!a.clip_x && !a.clip_y && a.clip_w == d->original.width &&
                        a.clip_h == d->original.height) {
                        a.clip_w = full.w;
                        a.clip_h = full.h;
                    }
                }
                if (a.id == d->original.placement_id && !ro) {
                    q.placement_id = a.id;
                    q.surface_id = d->original.surface_id;
                    q.generation = d->original.generation;
                }
                rc = append(stack, sizeof stack, &used, a);
                if (rc) return rc;
            }
        } else {
            uint32_t session = chosen ? d->chosen.session : d->room;
            if (!full.w || !full.h ||
                !source(d, session, chosen ? d->chosen.uuid : NULL, chosen ? 0 : d->surface, &s)) {
                rc = reply(d, 0, N2T_OP_DESKTOP_EVENT);
                if (rc) return rc;
                continue;
            }
            /* Spectators may type in their own private picker. */
            unsigned mode = chosen && ro ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER;
            n2t_desktop_placement a = place(s, 1, mode, full, full);
            a.overlay = !chosen;
            a.fit = 0;
            if (mode == N2T_VIEW_MODE_WRITER) {
                q.placement_id = 1;
                q.surface_id = s.surface_id;
                q.generation = s.generation;
            }
            rc = append(stack, sizeof stack, &used, a);
            if (rc) return rc;
            for (size_t i = 0; !chosen && i < d->ui.card_count; i++) {
                card *c = d->ui.cards + i;
                row *r = c->member;
                if (c->frame.w <= 0 || c->frame.h <= 0 || !source(d, r->session, r->uuid, 0, &s))
                    continue;
                box_rect clip = intersect(picker_pixels(&d->ui, c->box), full);
                clip = intersect(clip, c->frame);
                if (clip.w <= 0 || clip.h <= 0) continue;
                for (int j = 0; j < OVERVIEW_CARDS; j++) {
                    if (!matches(d->previews + j, r)) continue;
                    rc = append(stack, sizeof stack, &used,
                                place(s, i + 2, N2T_VIEW_MODE_PREVIEW, c->frame, clip));
                    if (rc) return rc;
                    break;
                }
            }
        }
        if (!close_picker && d->state.stack.len == used &&
            !memcmp(d->state.stack.data, stack, used) && d->state.placement_id == q.placement_id)
            return 0;
        q.stack = (n2t_bytes){stack, used};
        q.request_id = ++d->request;
        rc = reply(d, n2t_client_desktop_set_layout(d->manager, &q), N2T_OP_DESKTOP_RESULT);
        if (rc && rc != -EAGAIN) return rc;
        bool retry = rc == -EAGAIN;
        if (retry) d->error[0] = 0;
        rc = reply(d, 0, N2T_OP_DESKTOP_EVENT);
        if (rc || !retry) return rc;
    }
    return -EAGAIN;
}

static int sync_layout(desktop *d, bool closing)
{
    picker_ui *p = &d->ui;
    size_t count = closing ? 0 : p->card_count;
    bool applied = false;
    if (closing) {
        int rc = layout(d, true);
        if (rc) return rc;
        applied = true;
    }
    for (int i = 0; i < OVERVIEW_CARDS; i++) {
        binding *b = d->previews + i;
        if (!b->session) continue;
        size_t j = 0;
        while (j < count && !matches(b, p->cards[j].member)) j++;
        if (j < count && p->cards[j].frame.w > 0 && p->cards[j].frame.h > 0) continue;
        /* Remove every disappearing card from the stack before freeing its lease. */
        if (!applied) {
            int rc = layout(d, false);
            if (rc) return rc;
            applied = true;
        }
        int rc = release(d, b, N2T_RELEASE_REASON_CLOSE);
        if (rc && rc != -EREMOTEIO) return rc;
        b->session = 0;
    }
    for (size_t j = 0; j < count; j++) {
        card *c = p->cards + j;
        if (c->frame.w <= 0 || c->frame.h <= 0) continue;
        binding *slot = NULL;
        int i = 0;
        for (; i < OVERVIEW_CARDS; i++) {
            binding *b = d->previews + i;
            if (matches(b, c->member)) break;
            if (!b->session) slot = b;
        }
        if (i < OVERVIEW_CARDS || !slot) continue;
        int rc = attach(d, c->member, N2T_VIEW_MODE_PREVIEW, slot);
        if (rc && rc != -EREMOTEIO && rc != -EAGAIN) return rc;
    }
    return closing ? 0 : layout(d, false);
}

static int launch(desktop *d)
{
    picker_ui *p = &d->ui;
    row *r = p->current;
    char *cwd = p->folders ? r->value[KEY] : getcwd(NULL, 0);
    if (!cwd) return -errno;
    n2t_session_launch q = {.request_id = ++d->request,
                            .generation = d->generation,
                            .grace_seconds = launch_timeout(),
                            .plugin_id = str(r->value[PROGRAM]),
                            .name = str(p->form ? p->inputs[NAME].text : ""),
                            .mode = N2T_VIEW_MODE_WRITER,
                            .cwd = str(cwd)};
    q.persistent = q.name.len || r->persistent;
    int rc = picker_arguments(p, &q.argv);
    if (!rc) rc = acquired(d, n2t_client_session_launch(d->manager, &q), q.mode, &d->chosen);
    /* A running pre-upgrade host requires a folder label on new launches. */
    if (p->folders && rc == -EREMOTEIO && !q.name.len &&
        d->reply.mgmt_error.request_id == q.request_id &&
        d->reply.mgmt_error.failed_opcode == N2T_OP_SESSION_LAUNCH &&
        d->reply.mgmt_error.code == N2T_MGMT_CODE_INVALID_ARGUMENT) {
        const char *base = strrchr(cwd, '/');
        q.name = str(base && base[1] ? base + 1 : cwd);
        q.request_id = ++d->request;
        d->error[0] = 0;
        rc = acquired(d, n2t_client_session_launch(d->manager, &q), q.mode, &d->chosen);
    }
    free((void *)q.argv.data);
    if (!p->folders) free(cwd);
    return rc;
}

/* Only the owning tab manager can delegate a writer lease for detach. */
static int detach(desktop *d, row *r)
{
    uint8_t record[58];
    for (off_t pos = 0; d->leases >= 0; pos += sizeof record) {
        ssize_t n = pread(d->leases, record, sizeof record, pos);
        if (n == 0) break;
        n2t_session_renew q;
        if (n != sizeof record || n2t_decode_session_renew(&q, record, n) != n ||
            q.launch_id.len != 16 || q.lease.len != 24)
            return -EINVAL;
        if (q.session_id != r->session || memcmp(q.launch_id.data, r->uuid, 16) ||
            q.mode != N2T_VIEW_MODE_WRITER)
            continue;
        binding b = {.session = q.session_id};
        memcpy(b.uuid, r->uuid, 16);
        memcpy(b.token, q.lease.data, 24);
        return release(d, &b, N2T_RELEASE_REASON_DETACH);
    }
    return -EACCES;
}

static int move_tab(desktop *d, row *r, const char *action)
{
    tabs_state *tabs = d->tabs;
    size_t i = tabs_find(tabs, tab_id(r->session, r->uuid));
    if (!(d->caps & N2T_CAP_SESSION_MANAGE) || !tabs_writable(tabs, i)) return -EACCES;
    tabs_member *m = &tabs->rows[i].member;
    uint16_t group = TABS_LOOSE;
    size_t column = 0;
    if (!strcmp(action, "detach")) {
        if (m->group || m->mode != N2T_VIEW_MODE_WRITER) return -EACCES;
    } else if (!tabs_direction(tabs, i, action, true, &group, &column))
        return 0;

    if (group != m->group) {
        binding b = {.session = r->session};
        if (!group) {
            int rc = attach(d, r, N2T_VIEW_MODE_WRITER, &b);
            if (rc) return rc;
            if (!matches(&b, r)) return -EPROTO;
            m->mode = N2T_VIEW_MODE_WRITER;
            memcpy(m->lease, b.token, sizeof m->lease);
        } else {
            n2t_session_set_persist pin = {++d->request, r->session, {r->uuid, 16},
                                           N2T_PERSIST_ACTION_PIN};
            int rc = reply(d, n2t_client_session_set_persist(d->manager, &pin),
                           N2T_OP_SESSION_RESULT);
            if (rc) return rc;
            n2t_bytes data = d->reply.session_result.row;
            n2t_managed_info info;
            if (n2t_decode_managed_info(&info, data.data, data.len) != (int)data.len ||
                !tabs_update(&tabs->rows[i], info) || !info.persistent)
                return -EPROTO;
            if (!m->group) {
                memcpy(b.uuid, r->uuid, 16);
                memcpy(b.token, m->lease, sizeof b.token);
                rc = release(d, &b, N2T_RELEASE_REASON_DETACH);
                if (rc) return rc;
            }
        }
    }
    tabs_transfer(tabs, i, group, column);
    if (!tabs_save(d->leases, d->state.desktop_id, tabs)) return -EIO;
    return refresh(d);
}

static int action(desktop *d)
{
    picker_ui *p = &d->ui;
    const char *a = p->action;
    row *r = p->current;
    if (!a) return 0;
    p->done = false;
    p->action = NULL;
    if (!strcmp(a, "refresh")) {
        picker_search_refresh(&d->search);
        return refresh(d);
    }
    if (!strcmp(a, "pair")) {
        if (!p->can_pair || p->read_only) return -EACCES;
        if (puts("pair") < 0 || fflush(stdout)) return -EIO;
        return 0;
    }
    if (!r) return -EINVAL;
    int rc;
    if (!strcmp(r->value[CHOOSER], "remote")) {
        if (strcmp(a, "accept")) return -EACCES;
        if (printf("remote %s\n", r->value[KEY]) < 0 || fflush(stdout)) return -EIO;
        d->attaching = true;
        p->message = "Connecting to remote session…   Esc Cancel";
        return 0;
    }
    if (!strcmp(a, "accept")) {
        if (r->app || p->folders) {
            if (p->read_only) return -EACCES;
            rc = launch(d);
        } else if (d->tabs && !p->read_only &&
                   tabs_find(d->tabs, tab_id(r->session, r->uuid)) >= tabs_window(d->tabs)) {
            d->switching = true;
            d->chosen.session = r->session;
            memcpy(d->chosen.uuid, r->uuid, 16);
            rc = 0;
        } else {
            unsigned mode = p->read_only ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER;
            rc = attach(d, r, mode, &d->chosen);
            if (rc == -EAGAIN) {
                /* A hidden tab already has this mode on the same output. */
                n2t_desktop_source s;
                if (source(d, r->session, r->uuid, 0, &s)) {
                    d->chosen.session = r->session;
                    memcpy(d->chosen.uuid, r->uuid, 16);
                    rc = 0;
                }
            }
        }
        p->done = !rc;
        return rc;
    }
    if (p->read_only || !r->session) return -EACCES;
    if (!strcmp(a, "left") || !strcmp(a, "right") || !strcmp(a, "up") || !strcmp(a, "down"))
        return d->tabs ? move_tab(d, r, a) : picker_move_tab(p, a);
    if (*r->value[CHOOSER]) return -EACCES;
    if (p->confirm) {
        if (!d->prompt_frame || d->presented < d->prompt_frame) return 0;
        p->confirm = CONFIRM_NONE;
        p->focus = SEARCH;
    }
    n2t_bytes uuid = {r->uuid, 16};
    if (!strcmp(a, "rename")) {
        rc = reply(d,
                   n2t_client_session_rename(d->manager,
                                             &(n2t_session_rename){++d->request, r->session, uuid,
                                                                   str(p->inputs[NAME].text)}),
                   N2T_OP_SESSION_RESULT);
        if (!rc) p->renaming = false;
    } else if (!strcmp(a, "toggle") || !strcmp(a, "unpin")) {
        /* A stale picker row must never turn a pin into an unconfirmed unpin. */
        uint16_t op = !strcmp(a, "unpin") ? N2T_PERSIST_ACTION_UNPIN : N2T_PERSIST_ACTION_PIN;
        rc = reply(d,
                   n2t_client_session_set_persist(
                       d->manager, &(n2t_session_set_persist){++d->request, r->session, uuid, op}),
                   N2T_OP_SESSION_RESULT);
    } else if (!strcmp(a, "stop")) {
        rc = reply(d,
                   n2t_client_session_stop(d->manager,
                                           &(n2t_session_stop){++d->request, r->session, uuid}),
                   N2T_OP_SESSION_RESULT);
    } else if (!strcmp(a, "detach")) {
        if (d->tabs) return move_tab(d, r, a);
        rc = detach(d, r);
    } else
        return -EINVAL;
    return rc ? rc : refresh(d);
}

static bool selected_card_hit(picker_ui *p, float x, float y)
{
    for (size_t i = 0; i < p->card_count; i++) {
        if (p->cards[i].member != p->current) continue;
        box_rect b = picker_pixels(p, p->cards[i].box);
        return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h;
    }
    return false;
}

static void desktop_click(desktop *d, float x, float y, int64_t now)
{
    picker_ui *p = &d->ui;
    for (size_t i = 0; i < p->button_count; i++) {
        box_rect b = p->buttons[i].box;
        if (!(x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h)) continue;
        char key = p->buttons[i].key;
        d->last_click_ms = 0;
        p->clicked_key = NULL;
        if (key == '\r' || key == '\033')
            picker_key(p, (n2t_key_event){key == '\r' ? 40 : 41, 0, N2T_KEY_ACTION_PRESS});
        else
            picker_text(p, (n2t_string){&key, 1});
        return;
    }
    bool twice = d->last_click_ms && now - d->last_click_ms <= 400 &&
                 fabsf(x - d->last_click_x) <= 8 && fabsf(y - d->last_click_y) <= 8;
    bool repeat = twice || (d->tap_to_open && !p->read_only);
    /* A desktop double-click follows the selection even when the cards move. */
    if (d->tap_to_open && p->overview) repeat = repeat && selected_card_hit(p, x, y);
    picker_click(p, x, y, repeat);
    d->last_click_ms = twice ? 0 : now;
    d->last_click_x = x;
    d->last_click_y = y;
}

static int input(desktop *d)
{
    n2t_header h;
    const uint8_t *data;
    size_t len;
    int rc = receive(d->producer, &h, &data, &len, 5000);
    if (rc) return rc;
    picker_ui *p = &d->ui;
    if (h.opcode == N2T_OP_ERROR) return -EPROTO;
    if (h.target_id != d->surface) return 0;
    if (d->attaching && (h.opcode == N2T_OP_TEXT_INPUT || h.opcode == N2T_OP_POINTER_EVENT ||
                         h.opcode == N2T_OP_SCROLL_EVENT))
        return 0;
#define READ(type, v)                                                                              \
    n2t_##type v;                                                                                  \
    if (n2t_decode_##type(&v, data, len) != (int)len) return -EPROTO
    switch (h.opcode) {
    case N2T_OP_FRAME_ACK: {
        READ(frame_ack, ack);
        d->presented = ack.sequence;
        if (d->presented >= p->guard_frame) p->guard_frame = 0;
        return 0;
    }
    case N2T_OP_FOCUS_EVENT: {
        READ(focus_event, e);
        if (!e.focused && d->tap_to_open) p->clicked_key = NULL;
        if (e.focused || (!p->confirm && !p->pair_pressed)) return 0;
        p->pair_pressed = false;
        p->confirm = CONFIRM_NONE;
        p->focus = SEARCH;
        break;
    }
    case N2T_OP_KEY_EVENT: {
        READ(key_event, k);
        if (k.action == N2T_KEY_ACTION_RELEASE) return 0;
        if (d->attaching) {
            if (k.hid_usage == 41) {
                if (puts("remote-cancel") < 0 || fflush(stdout)) return -EIO;
                p->done = true;
            }
            return 0;
        }
        picker_key(p, k);
        break;
    }
    case N2T_OP_TEXT_INPUT: {
        READ(text_input, t);
        picker_text(p, t.text);
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        READ(pointer_event, m);
        if (p->confirm) {
            picker_confirm_pointer(p, &d->prompt, &m, d->prompt_frame, d->presented);
            break;
        }
        if (picker_pair_pointer(p, &m)) {
            d->last_click_ms = 0;
            break;
        }
        if (m.action != N2T_POINTER_ACTION_PRESS || m.button != 1) return 0;
        desktop_click(d, m.x, m.y, now_ms());
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        READ(scroll_event, w);
        picker_scroll(p, w.dy);
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        READ(resize_event, e);
        d->prompt_frame = 0;
        d->width = e.width;
        d->height = e.height;
        break;
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        READ(surface_configure, e);
        d->prompt_frame = 0;
        d->width = e.width;
        d->height = e.height;
        break;
    }
    case N2T_OP_SURFACE_DESTROY:
        p->done = true;
        break;
    default:
        return 0;
    }
#undef READ
    p->changed = true;
    return p->error;
}

static int run(desktop *d)
{
    int rc = refresh(d);
    if (rc) return rc;
    rc = n2t_client_session_create(d->producer, "Picker");
    if (rc) return rc;
    n2t_header h;
    const uint8_t *data;
    size_t len;
    rc = receive(d->producer, &h, &data, &len, 5000);
    if (rc) return rc;
    n2t_session_create room;
    if (h.opcode != N2T_OP_SESSION_CREATE ||
        n2t_decode_session_create(&room, data, len) != (int)len)
        return -EPROTO;
    d->room = room.session_id;
    d->width = d->state.width ? d->state.width : 800;
    d->height = d->state.height ? d->state.height : 480;
    rc = n2t_client_surface_create(d->producer, d->room, d->width, d->height, 1);
    if (!rc) rc = receive(d->producer, &h, &data, &len, 5000);
    if (rc) return rc;
    n2t_surface_create surface;
    if (h.opcode != N2T_OP_SURFACE_CREATE || h.target_id != d->room ||
        n2t_decode_surface_create(&surface, data, len) != (int)len)
        return -EPROTO;
    d->surface = surface.surface_id;
    picker_ui *p = &d->ui;
    while (!p->done) {
        if (d->stale) {
            rc = refresh(d);
            if (rc) return rc;
            p->changed = true;
        }
        if (p->changed) {
            rc = picker_layout(p, n2t_grid_cols(p->grid, d->width),
                               n2t_grid_rows(p->grid, d->height));
            if (!rc) rc = n2t_client_send_draw_list(d->producer, d->surface, &p->draw);
            if (!rc) rc = n2t_client_frame_commit(d->producer, d->surface, ++p->frame);
            /* A coalesced redraw can be the first visible frame of this prompt. */
            if (!p->confirm || p->confirm_clipped)
                d->prompt_frame = 0;
            else if (!d->prompt_frame) {
                n2t_ui_init(&d->prompt, NULL, p->grid.cw, p->grid.ch);
                d->prompt_frame = p->frame;
            }
            if (!rc) rc = n2t_client_flush(d->producer, 5000);
            p->changed = false;
            if (!rc) rc = sync_layout(d, false);
            if (rc) return rc;
            if (p->changed) continue;
        }
        if (d->stale) continue;
        if (d->search.pending) {
            rc = picker_search_step(&d->search, p, false);
            if (rc) return rc;
            if (p->changed) continue;
        }
        int ui = n2t_client_step(d->producer, 0), manager = n2t_client_step(d->manager, 0);
        if (ui < 0 || manager < 0) return ui < 0 ? ui : manager;
        /* Drain queued input, including Esc, before accepting a ready viewer. */
        if (d->attaching && !ui) {
            char result;
            ssize_t n = recv(STDIN_FILENO, &result, 1, MSG_DONTWAIT);
            if (n == 1) {
                if (result == 'A') {
                    if (puts("remote-attached") < 0 || fflush(stdout)) return -EIO;
                    break;
                }
                d->attaching = false;
                p->message = "Remote attach failed. Press F5 to refresh.";
                p->changed = true;
                continue;
            } else if (!n || (errno != EAGAIN && errno != EINTR))
                return -EIO;
        }
        if (!ui && !manager) {
            struct pollfd fds[] = {{n2t_client_fd(d->producer), POLLIN, 0},
                                   {n2t_client_fd(d->manager), POLLIN, 0},
                                   {d->search.pending ? d->search.control : -1, POLLIN, 0},
                                   {d->attaching ? STDIN_FILENO : -1, POLLIN, 0}};
            if (poll(fds, 4, -1) < 0 && errno != EINTR) return -errno;
            continue;
        }
        if (manager) {
            rc = reply(d, 0, 0);
            if (rc) return rc;
            p->changed = true;
            if (d->stale) continue;
        }
        if (ui) {
            rc = input(d);
            if (rc) return rc;
            if (p->done && p->action) {
                d->error[0] = 0;
                rc = action(d);
                if (rc == -ESTALE) {
                    rc = refresh(d);
                    if (!rc) p->message = "Catalog changed. Check the selection and try again.";
                }
                if (rc == -EREMOTEIO || rc == -EAGAIN || rc == -EINVAL || rc == -EACCES ||
                    rc == -ENOTSUP) {
                    p->message = *d->error       ? d->error
                                 : rc == -EACCES ? "No permission for this action"
                                                 : "Check launch arguments";
                    p->changed = true;
                } else if (rc)
                    return rc;
            }
        }
    }
    return 0;
}

static n2t_client *channel(const char *endpoint, int fd)
{
    if (fd < 0) return n2t_client_connect_uri(endpoint, NULL);
    n2t_transport *t = n2t_transport_unix_from_fd(fd);
    if (!t) return NULL;
    n2t_client *c = n2t_client_from_transport(t);
    if (!c) n2t_transport_destroy(t);
    return c;
}

static void managed_picker(desktop *d, n2t_picker_mode mode)
{
    const char *touch = getenv("N2T_PICKER_TOUCH");
    const char *pair = getenv("N2T_PICKER_PAIR"), *origin = getenv("N2T_DESKTOP_ORIGIN");
    d->tap_to_open = touch && !strcmp(touch, "1");
    d->ui.can_pair = (mode == PICKER_ALL || mode == PICKER_RUNNING) && pair && !strcmp(pair, "1") &&
                     n2t_origin_parse(origin, false).kind == N2T_ORIGIN_LOCAL;
}

int picker_desktop(n2t_picker_mode mode, const char *endpoint)
{
    desktop d = {.leases = -1};
    int manager = -1, producer = -1;
    if (!strncmp(endpoint, "fd:", 3)) {
        int *fds[] = {&manager, &producer, &d.leases};
        const char *s = endpoint + 3;
        for (int i = 0; i < 3; i++) {
            if (*s < '0' || *s > '9') return 1;
            char *end;
            errno = 0;
            long n = strtol(s, &end, 10);
            if (n > INT_MAX || errno) return 1;
            *fds[i] = n;
            if (i && !*end) break;
            if (*end != ',' || i == 2) return 1;
            s = end + 1;
        }
        if (manager == producer || d.leases == manager || d.leases == producer) return 1;
    }
    if (manager < 0)
        d.ui.origin = n2t_origin_parse(endpoint, false);
    else
        managed_picker(&d, mode);
    d.ui.overview = mode == PICKER_OVERVIEW;
    d.ui.tree = mode == PICKER_TREE;
    d.ui.running = mode == PICKER_RUNNING;
    d.ui.folders = mode == PICKER_FOLDERS;
    d.manager = channel(endpoint, manager);
    uint64_t required = N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_VIEW;
    int rc = d.manager ? n2t_client_handshake(d.manager, N2T_CLIENT_ROLE_PLUGIN,
                                              required | N2T_CAP_SESSION_MANAGE |
                                                  N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_LAUNCH |
                                                  N2T_CAP_CATALOG | (d.ui.overview ? N2T_CAP_PUBSUB : 0),
                                              "n2t-picker")
                       : -errno;
    if (!rc) {
        d.caps = n2t_client_get_info(d.manager)->caps;
        if ((d.caps & required) != required) rc = -ENOTSUP;
    }
    if (!rc) rc = reply(&d, 0, N2T_OP_DESKTOP_EVENT);
    if (!rc) {
        /* Keep the pre-picker stack alive across borrowed SDK replies. */
        d.original = d.state;
        d.saved = d.snapshot;
        d.snapshot = NULL;
        d.producer = channel(endpoint, producer);
        rc = d.producer ? n2t_client_handshake(d.producer, N2T_CLIENT_ROLE_PLUGIN,
                                               N2T_CAP_DRAW_LIST, "n2t-picker-ui")
                        : -errno;
    }
    if (!rc && !(n2t_client_get_info(d.producer)->caps & N2T_CAP_DRAW_LIST)) rc = -ENOTSUP;
    if (!rc && (d.ui.overview || d.ui.tree) && d.leases >= 0) {
        struct stat st;
        if (fstat(d.leases, &st))
            rc = -errno;
        else if (st.st_size == sizeof(tabs_checkpoint)) {
            d.tabs = calloc(1, sizeof *d.tabs);
            if (!d.tabs) rc = -ENOMEM;
        }
    }
    d.catalog = (mode == PICKER_ALL || d.ui.folders) && (d.caps & N2T_CAP_CATALOG) &&
                (d.caps & N2T_CAP_SESSION_LAUNCH);
    if (!rc && d.catalog && !d.ui.read_only) {
        rc = picker_load_json();
        if (!rc && d.ui.folders) rc = picker_open_roots(&d.roots);
    }
    if (!rc && manager >= 0 && (mode == PICKER_ALL || mode == PICKER_RUNNING) &&
        (d.leases < 0 || !n2t_configure_fd(d.leases, false)))
        picker_search_start(&d.search);
    if (!rc) rc = n2t_sandbox_no_fs();
    if (!rc) rc = run(&d);
    picker_search_close(&d.search);
    if (d.surface) {
        int restored = sync_layout(&d, true);
        if (restored && d.chosen.session) {
            d.chosen.session = 0;
            (void)sync_layout(&d, true);
        }
        if (!rc) rc = restored;
    }
    n2t_client_destroy(d.producer);
    n2t_client_destroy(d.manager);
    picker_close_roots(d.roots);
    free(d.tabs);
    free(d.saved);
    free(d.snapshot);
    if (!rc && manager >= 0) {
        if (!d.chosen.session)
            puts("cancel");
        else if (sodium_is_zero(d.chosen.uuid, sizeof d.chosen.uuid))
            printf("selected %u\n", d.chosen.session);
        else {
            char hex[33];
            sodium_bin2hex(hex, sizeof hex, d.chosen.uuid, sizeof d.chosen.uuid);
            printf("%s %u %s\n", d.switching ? "switch" : "selected", d.chosen.session, hex);
        }
        if (fflush(stdout) || ferror(stdout)) rc = -EIO;
    }
    picker_free(&d.ui);
    if (rc) fprintf(stderr, "n2t-picker: %s %s\n", strerror(-rc), d.error);
    return rc != 0;
}
