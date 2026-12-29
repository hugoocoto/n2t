#include "n2t_pubsub.h"
#include "n2t_sharing.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define BIT(id) (1u << (id))

/* Compare sets without relying on broker traversal order. */
static void recipients(n2t_pubsub *ps, const char *topic, int include_sender,
                       unsigned expected)
{
    uint32_t ids[4];
    size_t count;
    CHECK(n2t_pubsub_collect_recipients(ps, topic, strlen(topic), 1,
                                       include_sender, ids, 4, &count) == 0);
    CHECK(count <= 4);
    for (size_t i = 0; i < count; ++i) {
        CHECK(ids[i] <= 4 && (expected & BIT(ids[i])));
        expected &= ~BIT(ids[i]);
    }
    CHECK(expected == 0);
}

static void test_matching(void)
{
    n2t_pubsub ps;
    n2t_pubsub_init(&ps);
    CHECK(n2t_pubsub_subscribe(&ps, 1, "cwd.a", 5) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 2, "cwd.*", 5) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 3, "cwd.a", 5) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 1, "cwd.*", 5) == 0);
    recipients(&ps, "cwd.a", 1, BIT(1) | BIT(2) | BIT(3));
    recipients(&ps, "cwd.a", 0, BIT(2) | BIT(3));
    recipients(&ps, "cwd.abc", 1, BIT(1) | BIT(2));
    recipients(&ps, "cwd.a.b", 1, 0);
    recipients(&ps, "cwd", 1, 0);
    recipients(&ps, "cwd.", 1, 0);
    recipients(&ps, "cwdX.a", 1, 0);

    size_t count;
    uint32_t full[3], ids[3] = {0, 0, 99};
    CHECK(n2t_pubsub_collect_recipients(&ps, "cwd.a", 5, 1, 1, full, 3, &count) == 0);
    CHECK(count == 3);
    CHECK(n2t_pubsub_collect_recipients(&ps, "cwd.a", 5, 1, 1, ids, 2, &count)
          == -ENOBUFS);
    CHECK(count == 3 && ids[0] == full[0] && ids[1] == full[1] && ids[2] == 99);
    CHECK(n2t_pubsub_collect_recipients(&ps, "cwd.a", 5, 1, 0, NULL, 0, &count)
          == -ENOBUFS);
    CHECK(count == 2);
    CHECK(n2t_pubsub_collect_recipients(&ps, "cwd.", 4, 1, 1, NULL, 0, &count) == 0);
    CHECK(count == 0);

    CHECK(n2t_pubsub_unsubscribe(&ps, 2, "cwd.*", 5) == 0);
    recipients(&ps, "cwd.a", 1, BIT(1) | BIT(3));
    recipients(&ps, "cwd.b", 1, BIT(1));
    n2t_pubsub_remove_client(&ps, 1);
    recipients(&ps, "cwd.a", 1, BIT(3));
    recipients(&ps, "cwd.b", 1, 0);
    n2t_pubsub_free(&ps);
}

static void test_topic_bytes(void)
{
    n2t_pubsub ps;
    n2t_pubsub_init(&ps);
    CHECK(n2t_pubsub_subscribe(&ps, 1, ".*", 2) == 0);
    recipients(&ps, ".*", 1, BIT(1));
    recipients(&ps, ".b", 1, 0);
    CHECK(n2t_pubsub_subscribe(&ps, 2, "a.*", 3) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 3, "a..b", 4) == 0);
    recipients(&ps, "a..b", 1, BIT(3));

    CHECK(n2t_pubsub_subscribe(&ps, 4, "a.\0b", 4) == 0);
    uint32_t ids[2];
    size_t count;
    CHECK(n2t_pubsub_collect_recipients(&ps, "a.\0b", 4, 1, 1, ids, 2, &count) == 0);
    CHECK(count == 2 && ids[0] == 2 && ids[1] == 4);
    CHECK(n2t_pubsub_collect_recipients(&ps, "a.\0c", 4, 1, 1, ids, 2, &count) == 0);
    CHECK(count == 1 && ids[0] == 2);
    n2t_pubsub_free(&ps);
}

static void test_limits(void)
{
    n2t_pubsub ps;
    n2t_pubsub_init(&ps);
    char topic[257];
    memset(topic, 'a', sizeof topic);
    CHECK(n2t_pubsub_subscribe(&ps, 1, topic, 0) == -EINVAL);
    CHECK(n2t_pubsub_subscribe(&ps, 1, topic, 256) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 1, topic, 257) == -EMSGSIZE);
    CHECK(n2t_pubsub_unsubscribe(&ps, 1, topic, 257) == -EMSGSIZE);
    size_t count;
    uint32_t id;
    CHECK(n2t_pubsub_collect_recipients(&ps, topic, 257, 1, 1, &id, 1, &count)
          == -EMSGSIZE);
    CHECK(n2t_pubsub_collect_recipients(&ps, topic, 256, 1, 1, &id, 1, &count) == 0);
    CHECK(count == 1 && id == 1);
    CHECK(n2t_pubsub_unsubscribe(&ps, 1, topic, 256) == 0);

    for (int i = 0; i < 128; ++i) {
        int len = snprintf(topic, sizeof topic, "topic%d", i);
        CHECK(n2t_pubsub_subscribe(&ps, 1, topic, len) == 0);
    }
    CHECK(n2t_pubsub_subscribe(&ps, 1, "topic0", 6) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 1, "extra", 5) == -ENOSPC);
    CHECK(n2t_pubsub_subscribe(&ps, 2, "extra", 5) == 0);
    recipients(&ps, "extra", 1, BIT(2));
    recipients(&ps, "topic0", 1, BIT(1));
    CHECK(n2t_pubsub_unsubscribe(&ps, 1, "topic0", 6) == 0);
    CHECK(n2t_pubsub_subscribe(&ps, 1, "extra", 5) == 0);
    recipients(&ps, "extra", 1, BIT(1) | BIT(2));
    n2t_pubsub_free(&ps);
}

enum { MAIN = 10, OTHER = 20 };

static void viewers(n2t_sharing_state *s, unsigned count)
{
    n2t_sharing_init(s);
    for (unsigned i = 1; i <= count; ++i) {
        CHECK(n2t_sharing_set_client(s, i, N2T_CLIENT_ROLE_VIEWER, 0, 0) == 0);
        CHECK(n2t_sharing_attach(s, MAIN, i) == 0);
    }
}

static void permissions(n2t_sharing_state *s, uint32_t sid, uint32_t id,
                        int write, int read)
{
    n2t_clipboard_set msg = {.mime = {"text/plain", 10}};
    CHECK(n2t_sharing_can_send_input(s, sid, id) == write);
    CHECK(n2t_sharing_clipboard_set(s, sid, id, &msg) == (write ? 0 : -EACCES));
    CHECK(n2t_sharing_can_read_clipboard(s, sid, id) == read);
}

static void test_permissions(void)
{
    n2t_sharing_state s;
    viewers(&s, 2);
    CHECK(n2t_sharing_set_client(&s, 3, N2T_CLIENT_ROLE_PLUGIN, 0, 1) == -EINVAL);
    CHECK(n2t_sharing_set_client(&s, 4, N2T_CLIENT_ROLE_ADMIN, 0, 1) == -EINVAL);
    CHECK(n2t_sharing_attach(&s, MAIN, 3) == -ENOENT);
    CHECK(n2t_sharing_attach(&s, MAIN, 4) == -ENOENT);
    CHECK(n2t_sharing_set_client(&s, 2, N2T_CLIENT_ROLE_VIEWER, 1, 1) == 0);
    permissions(&s, MAIN, 1, 1, 0);
    permissions(&s, MAIN, 2, 0, 1);
    permissions(&s, OTHER, 2, 0, 0);
    CHECK(n2t_sharing_attach(&s, OTHER, 1) == 0);
    CHECK(n2t_sharing_set_surface_read_only(&s, MAIN, 1) == 0);
    permissions(&s, MAIN, 1, 0, 0);
    permissions(&s, MAIN, 2, 0, 1);
    permissions(&s, OTHER, 1, 1, 0);
    CHECK(n2t_sharing_set_surface_read_only(&s, MAIN, 0) == 0);
    permissions(&s, MAIN, 1, 1, 0);
    permissions(&s, MAIN, 2, 0, 1);
    CHECK(!n2t_sharing_set_focus(&s, MAIN, 2, 1));
    CHECK(!n2t_sharing_can_push_clipboard(&s, MAIN, 2));
    CHECK(!n2t_sharing_set_focus(&s, MAIN, 1, 1));
    CHECK(!n2t_sharing_can_push_clipboard(&s, MAIN, 1));
    CHECK(!n2t_sharing_set_client(&s, 1, N2T_CLIENT_ROLE_VIEWER, 0, 1));
    CHECK(n2t_sharing_can_push_clipboard(&s, MAIN, 1));
    CHECK(!n2t_sharing_set_client(&s, 2, N2T_CLIENT_ROLE_VIEWER, 0, 0));
    permissions(&s, MAIN, 1, 1, 1);
    CHECK(!n2t_sharing_can_push_clipboard(&s, MAIN, 1));
    n2t_sharing_free(&s);
}

static void test_clipboard(void)
{
    n2t_sharing_state s;
    viewers(&s, 1);
    CHECK(n2t_sharing_set_client(&s, 2, N2T_CLIENT_ROLE_SPECTATOR, 0, 1) == 0);
    CHECK(n2t_sharing_attach(&s, MAIN, 2) == 0);
    permissions(&s, MAIN, 2, 0, 1);
    char mime[] = "text/plain";
    uint8_t bytes[] = {'a', 0, 'b'};
    n2t_clipboard_set msg = {.mime = {mime, 10}, .data = {bytes, sizeof bytes}};
    n2t_clipboard_get plain = {.mime = {"text/plain", 10}};
    n2t_clipboard_get image = {.mime = {"image/jpeg", 10}};
    n2t_clipboard_data reply;
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &plain, &reply) == -ENOENT);
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 1, &msg) == 0);
    mime[0] = 'X';
    bytes[0] = 'z';
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 2, &msg) == -EACCES);
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &image, &reply) == -ENOENT);
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &plain, &reply) == 0);
    CHECK(reply.mime.len == 10 && !memcmp(reply.mime.data, "text/plain", 10));
    CHECK(reply.data.len == 3 && !memcmp(reply.data.data, "a\0b", 3));
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 1, &plain, &reply) == -EACCES);
    CHECK(!reply.mime.data && !reply.data.data);

    n2t_clipboard_get query = {.mime = {"", 0}};
    msg.mime = query.mime;
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 1, &msg) == -EINVAL);
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &query, &reply) == -EINVAL);
    query.mime = (n2t_string){"text", 4};
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &query, &reply) == -ENOENT);
    query.mime = (n2t_string){"Text/plain", 10};
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &query, &reply) == -ENOENT);
    msg.mime = (n2t_string){"text\0plain", 10};
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 1, &msg) == 0);
    query.mime = (n2t_string){"text\0plaiX", 10};
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &query, &reply) == -ENOENT);
    query.mime = msg.mime;
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &query, &reply) == 0);
    CHECK(reply.mime.len == 10 && !memcmp(reply.mime.data, "text\0plain", 10));

    /* Both counted fields have a four-byte length prefix. */
    size_t limit = N2T_MAX_PAYLOAD_LEN - 8 - image.mime.len;
    uint8_t *payload = calloc(limit + 1, 1);
    CHECK(payload != NULL);
    payload[limit - 1] = 42;
    msg.mime = image.mime;
    msg.data.data = payload;
    msg.data.len = limit;
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 1, &msg) == 0);
    msg.data.len++;
    payload[limit - 1] = 0;
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 1, &msg) == -EMSGSIZE);
    free(payload);
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &plain, &reply) == -ENOENT);
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &image, &reply) == 0);
    CHECK(reply.data.len == limit && reply.data.data[limit - 1] == 42);
    msg = (n2t_clipboard_set){.mime = plain.mime};
    CHECK(n2t_sharing_clipboard_set(&s, MAIN, 1, &msg) == 0);
    CHECK(n2t_sharing_clipboard_get(&s, MAIN, 2, &plain, &reply) == 0);
    CHECK(reply.data.len == 0);
    n2t_sharing_free(&s);
}

struct focus_log {
    unsigned count;
    uint32_t sid;
    int focused;
};

static void record_focus(void *context, uint32_t sid, const n2t_focus_event *event)
{
    struct focus_log *log = context;
    ++log->count;
    log->sid = sid;
    log->focused = event->focused;
}

static void test_focus(void)
{
    n2t_sharing_state s;
    viewers(&s, 3);
    struct focus_log log = {0};
    s.context = &log;
    s.on_focus = record_focus;
    CHECK(n2t_sharing_attach(&s, OTHER, 2) == 0);
    CHECK(n2t_sharing_set_focus(&s, OTHER, 1, 1) == -ENOENT);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 1) == 0);
    CHECK(log.count == 1 && log.sid == MAIN && log.focused == 1);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 1);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 2, 1) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 2, 1) == 0);
    CHECK(log.count == 1 && n2t_sharing_active_viewer(&s, MAIN) == 2);

    CHECK(n2t_sharing_set_focus(&s, OTHER, 2, 1) == 0);
    CHECK(log.count == 2 && log.sid == OTHER && log.focused == 1);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 1);
    CHECK(n2t_sharing_active_viewer(&s, OTHER) == 2);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 2, 0) == 0); /* stale loss */
    CHECK(log.count == 2 && n2t_sharing_focused_surface(&s, 2) == OTHER);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 3, 1) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 2, 1) == 0);
    CHECK(log.count == 3 && log.sid == OTHER && log.focused == 0);
    CHECK(n2t_sharing_active_viewer(&s, OTHER) == 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 2);

    n2t_sharing_remove_client(&s, 2);
    CHECK(n2t_sharing_focused_surface(&s, 2) == 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 3);
    n2t_sharing_detach(&s, MAIN, 3);
    CHECK(n2t_sharing_focused_surface(&s, 3) == 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 1 && log.count == 3);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 0) == 0);
    CHECK(log.count == 4 && log.sid == MAIN && log.focused == 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 0) == 0);
    CHECK(log.count == 4);
    n2t_sharing_free(&s);
}

static void test_spectator_focus(void)
{
    n2t_sharing_state s;
    viewers(&s, 2);
    struct focus_log log = {0};
    s.context = &log;
    s.on_focus = record_focus;
    CHECK(n2t_sharing_set_client(&s, 1, N2T_CLIENT_ROLE_VIEWER, 1, 0) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 1) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 2, 1) == 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 2);
    CHECK(n2t_sharing_set_client(&s, 2, N2T_CLIENT_ROLE_SPECTATOR, 0, 1) == 0);
    CHECK(n2t_sharing_focused_surface(&s, 2) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 2, 1) == -EACCES);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 1);
    CHECK(log.count == 1 && log.focused == 1);

    CHECK(n2t_sharing_set_client(&s, 1, N2T_CLIENT_ROLE_SPECTATOR, 0, 0) == 0);
    CHECK(n2t_sharing_focused_surface(&s, 1) == 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 1) == -EACCES);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 0) == 0);
    CHECK(log.count == 2 && log.sid == MAIN && !log.focused);
    n2t_sharing_free(&s);
}

struct presence_log {
    struct focus_log focus;
    unsigned recipients[5];
    int visible;
};

static void record_presence(void *context, uint32_t sid, uint32_t recipient,
                            const n2t_cursor_presence *p)
{
    struct presence_log *log = context;
    CHECK(sid == MAIN && recipient >= 1 && recipient <= 4);
    CHECK(p->client_id >= 1 && p->client_id <= 4 && recipient != p->client_id);
    CHECK(p->visible == log->visible);
    CHECK(p->x == 1.5f && p->y == 2.5f && p->color == 0xabcdef);
    unsigned *seen = &log->recipients[p->client_id];
    CHECK(!(*seen & BIT(recipient)));
    *seen |= BIT(recipient);
}

static void expect_presence(struct presence_log *log, unsigned from1, unsigned from2)
{
    CHECK(log->recipients[1] == from1 && log->recipients[2] == from2);
    CHECK(!log->recipients[3] && !log->recipients[4]);
    memset(log->recipients, 0, sizeof log->recipients);
}

static void test_presence(void)
{
    n2t_sharing_state s;
    viewers(&s, 3);
    struct presence_log log = {.visible = 1};
    s.context = &log;
    s.on_presence = record_presence;
    CHECK(n2t_sharing_set_client(&s, 4, N2T_CLIENT_ROLE_VIEWER, 0, 0) == 0);
    CHECK(n2t_sharing_attach(&s, OTHER, 4) == 0);
    CHECK(n2t_sharing_update_presence(&s, MAIN, 4, 1, 2, 0, 1) == -ENOENT);
    CHECK(n2t_sharing_update_presence(&s, MAIN, 1, NAN, 2, 0, 1) == -EINVAL);
    CHECK(n2t_sharing_update_presence(&s, MAIN, 1, 1.5f, 2.5f, 0xabcdef, 1) == 0);
    expect_presence(&log, BIT(2) | BIT(3), 0);
    const n2t_cursor_presence *p = n2t_sharing_get_presence(&s, MAIN, 1);
    CHECK(p && p->visible && p->client_id == 1 && p->x == 1.5f);
    CHECK(n2t_sharing_update_presence(&s, MAIN, 1, 1.5f, 2.5f, 0xabcdef, 1) == 0);
    expect_presence(&log, 0, 0);
    CHECK(n2t_sharing_set_surface_read_only(&s, MAIN, 1) == 0);
    CHECK(n2t_sharing_update_presence(&s, MAIN, 2, 1.5f, 2.5f, 0xabcdef, 1) == 0);
    expect_presence(&log, 0, BIT(1) | BIT(3));
    CHECK(n2t_sharing_attach(&s, MAIN, 4) == 0);
    expect_presence(&log, BIT(4), BIT(4));
    CHECK(n2t_sharing_attach(&s, MAIN, 4) == 0);
    expect_presence(&log, 0, 0);

    log.visible = 0;
    n2t_sharing_detach(&s, MAIN, 1);
    expect_presence(&log, BIT(2) | BIT(3) | BIT(4), 0);
    CHECK(!n2t_sharing_get_presence(&s, MAIN, 1));
    n2t_sharing_remove_client(&s, 2);
    expect_presence(&log, 0, BIT(3) | BIT(4));
    CHECK(!n2t_sharing_get_presence(&s, MAIN, 2));
    CHECK(n2t_sharing_attach(&s, MAIN, 2) == -ENOENT);
    CHECK(n2t_sharing_attach(&s, MAIN, 1) == 0);
    p = n2t_sharing_get_presence(&s, MAIN, 1);
    CHECK(p && !p->visible);
    expect_presence(&log, 0, 0);
    n2t_sharing_free(&s);
}

static void record_surface_focus(void *context, uint32_t sid, const n2t_focus_event *event)
{
    struct presence_log *log = context;
    record_focus(&log->focus, sid, event);
}

static void test_remove_surface(void)
{
    n2t_sharing_state s;
    viewers(&s, 2);
    struct presence_log log = {.visible = 1};
    s.context = &log;
    s.on_focus = record_surface_focus;
    s.on_presence = record_presence;
    for (unsigned id = 1; id <= 2; ++id) {
        CHECK(n2t_sharing_set_focus(&s, MAIN, id, 1) == 0);
        CHECK(n2t_sharing_update_presence(&s, MAIN, id, 1.5f, 2.5f, 0xabcdef, 1) == 0);
    }
    expect_presence(&log, BIT(2), BIT(1));
    CHECK(log.focus.count == 1 && log.focus.focused);
    CHECK(n2t_sharing_set_surface_read_only(&s, MAIN, 1) == 0);
    log.visible = 0;
    n2t_sharing_remove_surface(&s, MAIN);
    /* Viewer 2 leaves first, so only viewer 1 receives a cursor hide. */
    expect_presence(&log, 0, BIT(1));
    CHECK(log.focus.count == 2 && log.focus.sid == MAIN && !log.focus.focused);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 0);
    for (unsigned id = 1; id <= 2; ++id) {
        CHECK(n2t_sharing_focused_surface(&s, id) == 0);
        CHECK(!n2t_sharing_get_presence(&s, MAIN, id));
        CHECK(n2t_sharing_set_focus(&s, MAIN, id, 1) == -ENOENT);
    }
    for (unsigned id = 1; id <= 2; ++id) {
        CHECK(n2t_sharing_attach(&s, MAIN, id) == 0);
        const n2t_cursor_presence *p = n2t_sharing_get_presence(&s, MAIN, id);
        CHECK(p && !p->visible && p->x == 0 && p->y == 0 && p->color == 0);
        CHECK(n2t_sharing_can_send_input(&s, MAIN, id));
    }
    expect_presence(&log, 0, 0);
    CHECK(n2t_sharing_active_viewer(&s, MAIN) == 0);
    CHECK(n2t_sharing_set_focus(&s, MAIN, 1, 1) == 0);
    CHECK(log.focus.count == 3 && log.focus.focused);
    n2t_sharing_free(&s);
}

int main(void)
{
    test_matching();
    test_topic_bytes();
    test_limits();
    test_permissions();
    test_clipboard();
    test_focus();
    test_spectator_focus();
    test_presence();
    test_remove_surface();
    puts("pubsub and sharing tests passed");
    return 0;
}
