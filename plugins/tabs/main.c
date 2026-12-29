#include "n2t_sandbox.h"
#include "n2t_log.h"
#include "tabs_core.h"
#include "n2t_client.h"
#include "launch_defaults.h"
#include <errno.h>
#include <poll.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* The destination host passes admitted manager/UI sockets and retains a private
 * seekable checkpoint per output. Never send the checkpoint to a viewer.
 * stdin carries one resolved command ID per line, stdout one status per command.
 * open/select take decimal session ID and 32 hex launch digits, rename takes text. */
enum { MANAGER = 3, UI = 4, STATE = 5 };
static n2t_client *manager, *ui;
static tabs_state tabs;
static uint32_t request, strip;
static uint64_t frame;
static n2t_draw_builder draw;
static n2t_desktop_event desktop;
static uint8_t event_data[65536];
static bool refresh, repaint;
static n2t_management_reply reply;

static void check(bool ok, const char *what)
{
    if (!ok) {
        n2t_log_msg(N2T_LOG_ERROR, "%s", what);
        fprintf(stderr, "n2t-tabs: %s\n", what);
        exit(1);
    }
}

static n2t_client *connect_peer(int fd, uint64_t required, uint64_t optional)
{
    n2t_transport *t = n2t_transport_unix_from_fd(fd);
    n2t_client *c = n2t_client_from_transport(t);
    check(c && !n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, required | optional, "tabs") &&
              (n2t_client_get_info(c)->caps & required) == required,
          "missing desktop grant");
    return c;
}

static void save(void)
{
    check(tabs_save(STATE, desktop.desktop_id, &tabs), "cannot save tabs");
}

static void acknowledge(tabs_row *row)
{
    if (!row->ack_pending || tabs.readonly || row->member.mode != N2T_VIEW_MODE_WRITER) return;
    row->ack_pending = false;
    uint8_t data[17];
    memcpy(data, row->member.id.launch, 16);
    data[16] = row->reported;
    check(!n2t_client_event_publish(manager, row->member.id.session, N2T_ACTIVITY_ACK,
                                    (n2t_bytes){data, sizeof data}) &&
              !n2t_client_flush(manager, 5000), "cannot acknowledge tab activity");
}

static int receive(n2t_client *c, int timeout, n2t_header *h, const uint8_t **p, size_t *len)
{
    int rc = n2t_client_step(c, timeout);
    if (rc == 1) {
        int fd;
        rc = n2t_client_poll_frame(c, h, p, len, &fd);
        check(rc == 1 && fd < 0 && h->opcode != N2T_OP_ERROR, "invalid server frame");
    }
    check(rc >= 0 && (rc || !timeout), "server disconnected or timed out");
    return rc;
}

static void event(const uint8_t *p, size_t len)
{
    n2t_desktop_event next;
    check(len <= sizeof event_data, "oversized desktop");
    memcpy(event_data, p, len);
    check(n2t_decode_desktop_event(&next, event_data, len) == (int)len, "invalid desktop");
    if (desktop.width != next.width || desktop.height != next.height ||
        desktop.scale != next.scale || (desktop.focused && !next.focused) ||
        desktop.read_only != next.read_only) {
        tabs_cancel(&tabs);
        repaint = true;
    }
    desktop = next;
    tabs.origin.read_only = next.read_only;
    tabs.readonly =
        next.read_only || !(n2t_client_get_info(manager)->caps & N2T_CAP_SESSION_MANAGE);
}

/* Serialize requests while still handling unsolicited state and watch events. */
static int wait_for(int sent, uint16_t expected)
{
    if (sent)
        return sent;
    n2t_header h;
    const uint8_t *p;
    size_t len;
    while (receive(manager, expected ? 10000 : 0, &h, &p, &len)) {
        if (h.opcode == N2T_OP_DESKTOP_EVENT) {
            event(p, len);
            if (expected == h.opcode)
                return 0;
        } else if (h.opcode == N2T_OP_EVENT_PUBLISH) {
            n2t_event_publish update;
            if (n2t_decode_event_publish(&update, p, len) == (int)len)
                repaint |= tabs_activity(&tabs, h.target_id, update);
        } else if (h.opcode == N2T_OP_SESSION_EVENT)
            refresh = true;
        else {
            check(h.opcode == expected || h.opcode == N2T_OP_MGMT_ERROR, "unexpected reply");
            if (h.opcode == N2T_OP_DESKTOP_RESULT)
                return 0;
            check(!n2t_client_decode_management(&reply, &h, p, len), "invalid reply");
            return h.opcode == N2T_OP_MGMT_ERROR ? reply.mgmt_error.code : 0;
        }
    }
    return 0;
}

static void snapshot(bool watch)
{
    int rc = watch
                 ? n2t_client_session_watch(manager, &(n2t_session_watch){++request, 1})
                 : n2t_client_session_list_managed(manager, &(n2t_session_list_managed){++request});
    check(!wait_for(rc, N2T_OP_SESSION_SNAPSHOT) &&
              tabs_snapshot(&tabs, reply.session_snapshot.sessions),
          "cannot rebuild tabs");
    refresh = false;
    repaint = true;
}

static bool update(tabs_row *row, n2t_bytes encoded)
{
    n2t_managed_info info;
    return n2t_decode_managed_info(&info, encoded.data, encoded.len) == (int)encoded.len &&
           tabs_update(row, info);
}

static n2t_bytes launch(const tabs_row *row)
{
    return (n2t_bytes){row->member.id.launch, 16};
}

static bool release(tabs_row *r, uint16_t reason, tabs_id active)
{
    bool detach = reason == N2T_RELEASE_REASON_DETACH;
    bool history = (detach || reason == N2T_RELEASE_REASON_CLOSE) && !desktop.read_only &&
                   r->managed && r->member.mode == N2T_VIEW_MODE_WRITER &&
                   tabs_same(active, r->member.id) &&
                   (n2t_client_get_info(manager)->caps & N2T_CAP_SESSION_HISTORY);
    n2t_session_release q = {.request_id = ++request,
                             .session_id = r->member.id.session,
                             .launch_id = launch(r),
                             .lease = {r->member.lease, 24},
                             .save_history = history,
                             .reason = reason};
    int rc = wait_for(n2t_client_session_release(manager, &q), N2T_OP_SESSION_RELEASED);
    if (reason == N2T_RELEASE_REASON_LOST &&
        (rc == N2T_MGMT_CODE_LEASE_GONE || rc == N2T_MGMT_CODE_STALE_LAUNCH ||
         rc == N2T_MGMT_CODE_NOT_FOUND))
        return true;
    return !rc && (!detach || reply.session_released.persistent);
}

static int view(tabs_row *row, bool renew, uint16_t mode)
{
    tabs_member *m = &row->member;
    int rc =
        renew
            ? n2t_client_session_renew(
                  manager,
                  &(n2t_session_renew){++request, m->id.session, launch(row), {m->lease, 24}, mode})
            : n2t_client_session_attach_managed(
                  manager,
                  &(n2t_session_attach_managed){++request, m->id.session, launch(row), mode});
    rc = wait_for(rc, N2T_OP_SESSION_VIEW_REPLY);
    if (rc)
        return rc;
    n2t_session_view_reply v = reply.session_view_reply;
    check(v.mode == mode && v.lease.len == 24 && update(row, v.row) &&
              (!renew || !memcmp(m->lease, v.lease.data, 24)),
          "lease mismatch");
    memcpy(m->lease, v.lease.data, 24);
    m->mode = mode;
    row->timed = v.ttl_seconds != 0;
    if (!renew && row->timed)
        rc = view(row, true, mode);
    if (rc) {
        release(row, N2T_RELEASE_REASON_LOST, tabs.active);
        m->mode = 0;
        memset(m->lease, 0, sizeof m->lease);
        row->timed = false;
    }
    return rc;
}

static void renew_all(bool startup)
{
    for (size_t i = tabs_window(&tabs); i-- > 0;) {
        tabs_row *row = &tabs.rows[i];
        if (!startup && !row->timed)
            continue;
        int rc = view(row, true, row->member.mode);
        if (rc) {
            check(rc == N2T_MGMT_CODE_LEASE_GONE || rc == N2T_MGMT_CODE_STALE_LAUNCH ||
                      rc == N2T_MGMT_CODE_NOT_FOUND,
                  "cannot renew tab");
            tabs_transfer(&tabs, i, TABS_LOOSE, 0);
            refresh = true;
        }
    }
}

static bool pin(tabs_row *r, uint16_t action)
{
    return !wait_for(n2t_client_session_set_persist(
                         manager, &(n2t_session_set_persist){++request, r->member.id.session,
                                                             launch(r), action}),
                     N2T_OP_SESSION_RESULT) &&
           update(r, reply.session_result.row) && (action != N2T_PERSIST_ACTION_PIN || r->pinned);
}

static void undo_attach(size_t start, uint16_t group, size_t last_column)
{
    for (size_t i = tabs_window(&tabs); i-- > start;) {
        if (release(&tabs.rows[i], N2T_RELEASE_REASON_LOST, tabs.active))
            tabs_transfer(&tabs, i, group, last_column);
        last_column = 0;
    }
    refresh = true;
}

static bool attach(tabs_id id, bool spectator, bool switching)
{
    size_t index = tabs_find(&tabs, id);
    if (index == tabs.count)
        return false;
    uint16_t group = tabs.rows[index].member.group;
    uint16_t mode = spectator || tabs.readonly ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER;
    if (group) {
        size_t active = tabs_find(&tabs, tabs.active);
        if (!switching && active < tabs.count && mode == N2T_VIEW_MODE_WRITER &&
            tabs.rows[active].member.mode == N2T_VIEW_MODE_SPECTATOR)
            return false;
        bool restore = group != TABS_LOOSE && tabs.rows[index].pinned;
        size_t start = tabs_window(&tabs);
        if (view(&tabs.rows[index], false, mode))
            return false;
        tabs_transfer(&tabs, index, 0, start);
        if (restore && tabs.rows[start].pinned) {
            size_t pos = start;
            for (size_t i = start + 1; i < tabs.count; i++) {
                tabs_row *r = &tabs.rows[i];
                if (r->member.group != group || !r->pinned)
                    continue;
                int rc = view(r, false, mode);
                if (rc == N2T_MGMT_CODE_NOT_FOUND || rc == N2T_MGMT_CODE_STALE_LAUNCH) {
                    refresh = true;
                    continue;
                }
                if (rc) {
                    /* Put a later target back behind the siblings we haven't restored. */
                    undo_attach(start, group, i <= index ? index - i + 1 : 0);
                    return false;
                }
                if (!r->pinned) {
                    check(release(r, N2T_RELEASE_REASON_LOST, tabs.active), "cannot discard stale restoration");
                    tabs_transfer(&tabs, i, TABS_LOOSE, 0);
                    continue;
                }
                tabs_transfer(&tabs, i, 0, i <= index ? pos++ : tabs_window(&tabs));
            }
        }
    } else if (spectator && tabs.rows[index].member.mode != mode)
        return false;
    tabs_focus(&tabs, tabs_find(&tabs, id));
    return true;
}

static bool close_window(void)
{
    tabs_id active = tabs.active;
    // Releasing the visible stream can disconnect a viewer with queued frames. Close it last.
    size_t index = tabs_find(&tabs, active);
    if (index < tabs_window(&tabs))
        tabs_transfer(&tabs, index, 0, 0);
    bool ok = true;
    for (size_t i = tabs_window(&tabs); i-- > 0;) {
        if (release(&tabs.rows[i], N2T_RELEASE_REASON_CLOSE, active))
            tabs_transfer(&tabs, i, TABS_LOOSE, 0);
        else
            ok = false;
    }
    save();
    return ok;
}

static bool detach_window(tabs_id target)
{
    size_t n = tabs_window(&tabs);
    if (tabs.readonly)
        return false;
    for (size_t i = 0; i < n; i++) {
        tabs_row *r = &tabs.rows[i];
        if (r->member.mode != N2T_VIEW_MODE_SPECTATOR &&
            (r->member.mode != N2T_VIEW_MODE_WRITER || !r->managed))
            return false;
    }
    size_t pinned = 0;
    for (size_t i = 0; i < n; i++) {
        if (tabs.rows[i].member.mode == N2T_VIEW_MODE_SPECTATOR)
            continue;
        if (!pin(&tabs.rows[i], N2T_PERSIST_ACTION_PIN)) {
            fprintf(stderr, "n2t-tabs: %zu pins verified, no tabs released\n", pinned);
            return false;
        }
        pinned++;
    }
    tabs_id active = tabs.active, selected = tabs.selected;
    size_t index = tabs_find(&tabs, target);
    uint16_t previous = index < tabs.count ? tabs.rows[index].member.group : 0;
    size_t column = 0;
    if (previous == TABS_LOOSE)
        while (column < index && tabs.rows[index - column - 1].member.group == TABS_LOOSE)
            column++;
    /* Restore first so a failed attach keeps the window and a vacated number can be reused. */
    if (target.session ? !attach(target, false, true) : !pinned)
        return false;
    uint16_t group = tabs_free_group(&tabs);
    save();
    tabs_member released[TABS_MAX];
    for (size_t i = 0; i < n; i++) {
        released[i] = tabs.rows[0].member;
        bool writer = tabs.rows[0].member.mode == N2T_VIEW_MODE_WRITER;
        if (!release(&tabs.rows[0], writer ? N2T_RELEASE_REASON_DETACH : N2T_RELEASE_REASON_CLOSE,
                     active)) {
            undo_attach(n - i, previous, column);
            while (i) {
                tabs_member *m = &released[--i];
                size_t parked = tabs_find(&tabs, m->id);
                if (!view(&tabs.rows[parked], false, m->mode))
                    tabs_transfer(&tabs, parked, 0, 0);
            }
            if (tabs_find(&tabs, active) < tabs_window(&tabs))
                tabs.active = active;
            tabs.selected = tabs_find(&tabs, selected) < tabs.count ? selected : tabs.active;
            save();
            return false;
        }
        tabs_transfer(&tabs, 0, writer ? group : TABS_LOOSE, TABS_MAX);
        save();
    }
    return true;
}

static bool move(size_t i, uint16_t group, size_t pos)
{
    tabs_row *r = &tabs.rows[i];
    if (group != r->member.group) {
        if (!group) {
            if (view(r, false, N2T_VIEW_MODE_WRITER))
                return false;
        } else {
            if (!pin(r, N2T_PERSIST_ACTION_PIN))
                return false;
            if (!r->member.group && !release(r, N2T_RELEASE_REASON_DETACH, tabs.active))
                return false;
        }
    }
    tabs_transfer(&tabs, i, group, pos);
    return true;
}

static bool new_tab(void)
{
    size_t i = tabs_find(&tabs, tabs.active);
    if (tabs.readonly || tabs.count == TABS_MAX ||
        (i < tabs.count && tabs.rows[i].member.mode != N2T_VIEW_MODE_WRITER))
        return false;
    n2t_catalog_list query = {.request_id = ++request, .priority_id = {"term", 4}};
    if (wait_for(n2t_client_catalog_list(manager, &query), N2T_OP_CATALOG_REPLY))
        return false;
    char *cwd = getcwd(NULL, 0);
    if (!cwd)
        return false;
    n2t_session_launch q = {.request_id = ++request,
                            .generation = reply.catalog_reply.generation,
                            .plugin_id = query.priority_id,
                            .cwd = {cwd, strlen(cwd)},
                            .mode = N2T_VIEW_MODE_WRITER,
                            .persistent = launch_persistent("term", false),
                            .grace_seconds = launch_timeout()};
    int rc = n2t_client_session_launch(manager, &q);
    free(cwd);
    if (wait_for(rc, N2T_OP_SESSION_VIEW_REPLY))
        return false;
    n2t_session_view_reply v = reply.session_view_reply;
    tabs_row row = {.member.mode = q.mode, .timed = v.ttl_seconds != 0};
    check(v.mode == q.mode && v.lease.len == 24 && update(&row, v.row), "invalid launch");
    memcpy(row.member.lease, v.lease.data, 24);
    if (row.timed && view(&row, true, q.mode))
        return false;
    size_t pos = tabs_window(&tabs);
    tabs.rows[tabs.count++] = row;
    tabs_transfer(&tabs, tabs.count - 1, 0, pos);
    tabs.active = tabs.selected = row.member.id;
    return true;
}

static bool rename_session(tabs_row *r, const char *arg)
{
    size_t len = strlen(arg);
    if (!len || len >= sizeof r->name)
        return false;
    n2t_session_rename q = {++request, r->member.id.session, launch(r), {arg, len}};
    return !wait_for(n2t_client_session_rename(manager, &q), N2T_OP_SESSION_RESULT) &&
           update(r, reply.session_result.row);
}

static bool modal_command(const char *cmd)
{
    if (!strcmp(cmd, "presented"))
        return false;
    if (!strcmp(cmd, "accept") || !strcmp(cmd, "yes"))
        snapshot(false);
    if (!tabs.prompt.session)
        return false;
    size_t i = tabs_find(&tabs, tabs.prompt);
    bool renaming = tabs.renaming;
    if (!tabs_modal(&tabs, i, cmd))
        return true;
    tabs_row *r = &tabs.rows[i];
    if (renaming)
        return rename_session(r, tabs.draft);
    refresh = true;
    return !wait_for(
               n2t_client_session_stop(
                   manager, &(n2t_session_stop){++request, r->member.id.session, launch(r)}),
               N2T_OP_SESSION_RESULT) &&
           update(r, reply.session_result.row);
}

static void begin_popout(void)
{
    if (!tabs_begin_popout(&tabs)) {
        puts("popout.denied");
        return;
    }
    tabs_member popout = tabs.popout;
    char uuid[33];
    sodium_bin2hex(uuid, sizeof uuid, popout.id.launch, 16);
    printf("popout %u %s %s\n", popout.id.session, uuid,
           desktop.read_only || popout.mode == N2T_VIEW_MODE_SPECTATOR ? "ro" : "rw");
}

static bool update_layout(void);

static bool command(char *cmd)
{
    if (!strcmp(cmd, "popout.ok") || !strcmp(cmd, "popout.failed"))
        return tabs_finish_popout(&tabs, !strcmp(cmd, "popout.ok"), update_layout, release);
    char *arg = strchr(cmd, ' ');
    if (arg)
        *arg++ = 0;
    if (tabs.prompt.session)
        return !strncmp(cmd, "modal.", 6) && modal_command(cmd + 6);
    bool switching = !strcmp(cmd, "switch");
    if (switching || !strcmp(cmd, "open") || !strcmp(cmd, "spectate") || !strcmp(cmd, "select")) {
        if (!arg)
            return false;
        char *end;
        unsigned long session = strtoul(arg, &end, 10);
        if (!session || session > UINT32_MAX || *end != ' ' || strlen(++end) != 32)
            return false;
        tabs_id id = {.session = session};
        if (sodium_hex2bin(id.launch, 16, end, 32, NULL, NULL, NULL))
            return false;
        size_t index = tabs_find(&tabs, id);
        if (index == tabs.count)
            return false;
        if (!strcmp(cmd, "select")) {
            tabs.selected = id;
            return true;
        }
        if (switching && tabs.rows[index].member.group)
            return detach_window(id);
        return attach(id, !strcmp(cmd, "spectate"), false);
    }
    if (!strcmp(cmd, "desktop.detach"))
        return detach_window((tabs_id){0});
    if (!strcmp(cmd, "desktop.tab.new"))
        return new_tab();
    if (strcmp(cmd, "desktop.tab.detach") && !strncmp(cmd, "desktop.tab.", 12))
        return tabs_switch(&tabs, cmd + 12);
    bool overview = !strncmp(cmd, "overview.", 9);
    if (!overview && strncmp(cmd, "desktop.", 8))
        return false;
    cmd += overview ? 9 : 8;
    if (overview && !strcmp(cmd, "attention")) {
        tabs.attention_only = !tabs.attention_only;
        if (!tabs.selected.session) tabs.selected = tabs.active;
        tabs_overview_selection(&tabs);
        return true;
    }
    size_t i = overview ? tabs_overview_selection(&tabs) : tabs_find(&tabs, tabs.active);
    if (i == tabs.count)
        return false;
    tabs_row *r = &tabs.rows[i];
    if (overview) {
        bool moving = !strncmp(cmd, "move_", 5);
        size_t pos;
        uint16_t group;
        if (tabs_direction(&tabs, i, moving ? cmd + 5 : cmd, moving, &group, &pos)) {
            if (moving)
                return move(i, group, pos);
            tabs.selected = tabs.rows[pos].member.id;
            return true;
        }
        if (!strcmp(cmd, "accept"))
            return attach(tabs.selected, false, false);
    }
    if (!tabs_writable(&tabs, i))
        return false;
    if (!strcmp(cmd, "stop") || (!overview && !strcmp(cmd, "rename") && !arg)) {
        tabs_modal(&tabs, i, cmd);
        return true;
    }
    if (!strcmp(cmd, "persist"))
        return pin(r, N2T_PERSIST_ACTION_TOGGLE);
    if (!strcmp(cmd, "tab.detach") || !strcmp(cmd, "detach"))
        return !r->member.group && move(i, TABS_LOOSE, 0);
    if (!strcmp(cmd, "rename") && arg)
        return rename_session(r, arg);
    return false;
}

static void create_strip(void)
{
    n2t_header h;
    const uint8_t *p;
    size_t len;
    n2t_session_create session;
    n2t_surface_create surface;
    check(!n2t_client_session_create(ui, "tabs") && receive(ui, 5000, &h, &p, &len) &&
              h.opcode == N2T_OP_SESSION_CREATE &&
              n2t_decode_session_create(&session, p, len) == (int)len,
          "private room unavailable");
    check(!n2t_client_surface_create(ui, session.session_id, desktop.width ? desktop.width : 800,
                                     tabs_strip_height(), 1) &&
              receive(ui, 5000, &h, &p, &len) && h.opcode == N2T_OP_SURFACE_CREATE &&
              n2t_decode_surface_create(&surface, p, len) == (int)len,
          "cannot create tab strip");
    strip = surface.surface_id;
    check(!n2t_draw_builder_init(&draw), "cannot initialize drawing");
}

static bool update_layout(void)
{
    if (!desktop.width || !desktop.height)
        return false;
    uint8_t stack[154];
    n2t_desktop_set_layout layout;
    check(!tabs_layout(&tabs, &desktop, strip, stack, &layout), "invalid sources");
    if (desktop.stack.len == layout.stack.len &&
        (!layout.stack.len || !memcmp(desktop.stack.data, stack, layout.stack.len)) &&
        desktop.placement_id == layout.placement_id && desktop.surface_id == layout.surface_id &&
        desktop.generation == layout.generation)
        return true;
    /* A layout conflict can leave the prompt waiting for its first full-size frame. */
    if (tabs.prompt.session && !tabs.prompt_frame)
        repaint = true;
    layout.request_id = ++request;
    int rc = wait_for(n2t_client_desktop_set_layout(manager, &layout), N2T_OP_DESKTOP_RESULT);
    check(!rc || rc == N2T_MGMT_CODE_CONFLICT, "layout rejected");
    wait_for(0, N2T_OP_DESKTOP_EVENT);
    return !rc;
}

static void sync_desktop(void)
{
    wait_for(0, 0);
    if (refresh)
        snapshot(false);
    /* The server accepts acknowledgements only for the focused writer in the applied layout. */
    if (update_layout() && desktop.focused && desktop.placement_id == 1) {
        size_t i = tabs_find(&tabs, tabs.active);
        if (i < tabs.count) acknowledge(&tabs.rows[i]);
    }
    if (!repaint)
        return;
    uint32_t width = desktop.width ? desktop.width : 800;
    int action = tabs_draw(&tabs, width, desktop.height, &draw);
    if (action > 0) {
        modal_command(action == TABS_CONFIRM ? "yes" : "cancel");
        update_layout();
        action = tabs_draw(&tabs, desktop.width, desktop.height, &draw);
    }
    if (!tabs.prompt.session)
        save();
    check(!action && !n2t_client_send_draw_list(ui, strip, &draw) &&
              !n2t_client_frame_commit(ui, strip, ++frame) && !n2t_client_flush(ui, 5000),
          "cannot draw tabs");
    if (tabs.prompt.session && !tabs.popup.modal) {
        tabs.prompt_frame = 0;
        tabs.presented = false;
    } else if (tabs.prompt.session && !tabs.prompt_frame && desktop.surface_id == strip)
        tabs.prompt_frame = frame;
    repaint = false;
}

static time_t seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--n2t-describe")) {
        puts("{\"schema_version\":1,\"id\":\"tabs\",\"name\":\"Tabs\","
             "\"description\":\"Manage session tabs and restore window groups.\","
             "\"version\":\"0.3\",\"roles\":[\"desktop\"],\"provides\":[\"tabs\"],"
             "\"protocol_version\":\"1.2\",\"min_protocol\":\"1.2\",\"capabilities\":{"
             "\"required\":[\"DRAW_LIST\"],"
             "\"optional\":[\"SESSION_LIST\",\"SESSION_WATCH\",\"SESSION_VIEW\",\"DESKTOP_LAYOUT\","
             "\"SESSION_MANAGE\",\"SESSION_HISTORY\",\"CATALOG\",\"SESSION_LAUNCH\",\"PUBSUB\"]},"
             "\"arguments\":[]}");
        return 0;
    }
    n2t_log_init("n2t-tabs");
    n2t_log_crash_init();
    n2t_log_msg(N2T_LOG_INFO, "starting");
    check(argc == 1, "expected inherited desktop channels or --n2t-describe");
    tabs.origin = n2t_origin_parse(getenv("N2T_DESKTOP_ORIGIN"), false);
    manager = connect_peer(MANAGER,
                           N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_VIEW |
                               N2T_CAP_DESKTOP_LAYOUT,
                           N2T_CAP_SESSION_MANAGE | N2T_CAP_SESSION_HISTORY | N2T_CAP_CATALOG |
                               N2T_CAP_SESSION_LAUNCH | N2T_CAP_PUBSUB);
    wait_for(0, N2T_OP_DESKTOP_EVENT);
    check(tabs_load(STATE, desktop.desktop_id, &tabs), "invalid or non-private checkpoint");
    snapshot(true);
    renew_all(true);
    ui = connect_peer(UI, N2T_CAP_DRAW_LIST, 0);
    check(!n2t_sandbox_no_fs(), "cannot sandbox tabs");
    create_strip();
    setvbuf(stdout, NULL, _IOLBF, 0);
    sync_desktop();
    puts("ready");
    const char *exit_empty_env = getenv("N2T_TABS_EXIT_ON_EMPTY");
    bool exit_on_empty = exit_empty_env && !strcmp(exit_empty_env, "1");
    const char *restore_env = getenv("N2T_TABS_RESTORING");
    bool restoring = restore_env && !strcmp(restore_env, "1");
    bool had_tabs = tabs_window(&tabs) > 0 || restoring;
    if (exit_on_empty && had_tabs && !tabs_window(&tabs)) {
        puts("empty");
        goto done;
    }
    time_t renew = seconds() + 10;
    char line[2048];
    size_t used = 0;
    for (;;) {
        struct pollfd fds[] = {{MANAGER, POLLIN, 0}, {UI, POLLIN, 0}, {0, POLLIN, 0}};
        int rc = poll(fds, 3, refresh || repaint ? 0 : 1000);
        if (rc < 0 && errno == EINTR)
            continue;
        check(rc >= 0, "poll failed");
        n2t_header h;
        const uint8_t *p;
        size_t len;
        while (receive(ui, 0, &h, &p, &len)) {
            if (h.opcode == N2T_OP_RESIZE_EVENT && h.target_id == strip) {
                /* Switching between the strip and popup resizes our own surface.
                 * Desktop events invalidate prompts on real output changes. */
                repaint = true;
            } else if (h.opcode == N2T_OP_FRAME_ACK && h.target_id == strip) {
                n2t_frame_ack ack;
                check(n2t_decode_frame_ack(&ack, p, len) == (int)len, "invalid frame ack");
                if (tabs.prompt_frame && ack.sequence >= tabs.prompt_frame)
                    tabs_modal(&tabs, tabs_find(&tabs, tabs.prompt), "presented");
            } else if (h.opcode == N2T_OP_POINTER_EVENT && h.target_id == strip) {
                n2t_pointer_event pointer;
                if (n2t_decode_pointer_event(&pointer, p, len) == (int)len) {
                    if (tabs.presented) {
                        n2t_ui_feed_pointer(&tabs.popup, &pointer);
                        repaint = true;
                    } else if (!tabs.prompt.session) {
                        tabs_ptr_result result =
                            tabs_pointer(&tabs, desktop.width ? desktop.width : 800, &pointer);
                        if (result == TABS_PTR_COMMIT)
                            save();
                        if (result != TABS_PTR_NONE)
                            repaint = true;
                    }
                }
            } else if (h.opcode == N2T_OP_TEXT_INPUT && h.target_id == strip &&
                       tabs.renaming && tabs.presented) {
                n2t_text_input text;
                if (n2t_decode_text_input(&text, p, len) == (int)len) {
                    n2t_ui_feed_text(&tabs.popup, &text);
                    repaint = true;
                }
            } else if (h.opcode == N2T_OP_KEY_EVENT && h.target_id == strip &&
                       tabs.prompt.session) {
                n2t_key_event k;
                if (n2t_decode_key_event(&k, p, len) == (int)len &&
                    (k.action == N2T_KEY_ACTION_PRESS ||
                     (tabs.renaming && k.action == N2T_KEY_ACTION_REPEAT))) {
                    if (k.hid_usage >> 16 == 7)
                        k.hid_usage &= 0xffff;
                    if (tabs.renaming && k.hid_usage != 41) {
                        if (tabs.presented) {
                            n2t_ui_feed_key(&tabs.popup, &k);
                            repaint = true;
                        }
                        continue;
                    }
                    bool yes = tabs.confirm;
                    n2t_confirm_result result = n2t_ui_confirm_key(k.hid_usage, k.modifiers, &yes);
                    if (result == N2T_CONFIRM_NO)
                        modal_command("cancel");
                    else if (tabs.presented && result == N2T_CONFIRM_YES)
                        modal_command("yes");
                    else if (tabs.presented && result == N2T_CONFIRM_CHANGED)
                        tabs.confirm = yes;
                    if (result != N2T_CONFIRM_NONE) repaint = true;
                }
            }
        }
        if (seconds() >= renew) {
            renew_all(false);
            renew = seconds() + 10;
        }
        sync_desktop();
        if (tabs_window(&tabs) > 0)
            had_tabs = true;
        else if (exit_on_empty && had_tabs) {
            puts("empty");
            goto done;
        }
        if (fds[2].revents) {
            char input[2048];
            ssize_t n = read(0, input, sizeof input);
            if (!n)
                break;
            check(n > 0, "command channel failed");
            for (ssize_t i = 0; i < n; i++) {
                char ch = input[i];
                check(ch && used < sizeof line - 1, "invalid command");
                if (ch != '\n') {
                    line[used++] = ch;
                    continue;
                }
                line[used] = 0;
                used = 0;
                if (!strcmp(line, "desktop.tab.popout")) {
                    begin_popout();
                    continue;
                }
                bool closing = !strcmp(line, "close");
                bool ok = closing ? close_window() : command(line);
                if (closing && ok) {
                    puts("ok");
                    goto done;
                }
                repaint = true;
                sync_desktop();
                puts(ok ? "ok" : "denied");
                if (ok && (!strcmp(line, "open") || !strcmp(line, "spectate") ||
                           !strcmp(line, "switch")))
                    had_tabs = true;
                if (tabs_window(&tabs) > 0)
                    had_tabs = true;
                else if (exit_on_empty && had_tabs) {
                    puts("empty");
                    goto done;
                }
            }
        }
    }
done:
    n2t_draw_builder_free(&draw);
    n2t_client_destroy(ui);
    n2t_client_destroy(manager);
    return 0;
}
