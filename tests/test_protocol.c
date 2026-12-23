#include "n2t_proto.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do {                                                      \
    if (!(expr)) {                                                            \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr);     \
        exit(EXIT_FAILURE);                                                   \
    }                                                                         \
} while (0)

/* Leave the encoded bytes in buf for wire checks and borrowed slice checks. */
#define ROUND_TRIP(kind, input, output, size) do {                            \
    const int count = (size);                                                 \
    CHECK(n2t_encode_##kind(buf, count, NULL) == -EINVAL);                    \
    CHECK(n2t_decode_##kind(NULL, buf, count) == -EINVAL);                     \
    memset(buf, 0xa5, (size_t)count + 1);                                     \
    CHECK(n2t_encode_##kind(buf, count, &(input)) == count);                   \
    CHECK(buf[count] == 0xa5);                                                \
    CHECK(n2t_decode_##kind(&(output), buf, count) == count);                  \
    for (int i = 0; i < count; ++i) {                                         \
        CHECK(n2t_decode_##kind(&(output), buf, i) == -ENOBUFS);               \
        CHECK(n2t_encode_##kind(buf, i, &(input)) == -ENOBUFS);                \
    }                                                                         \
    CHECK(n2t_decode_##kind(&(output), buf, count + 1) == count);              \
} while (0)

/* Corrupt a slice length without changing the other fields. */
#define BAD_PREFIX(kind, output, offset, size) do {                           \
    uint8_t saved[4];                                                         \
    memcpy(saved, buf + (offset), 4);                                         \
    memset(buf + (offset), 0xff, 4);                                          \
    CHECK(n2t_decode_##kind(&(output), buf, size) == -EMSGSIZE);               \
    memcpy(buf + (offset), saved, 4);                                         \
} while (0)

/* Message codecs consume one payload. The caller must compare the result
 * with the frame length, including for messages with no wire fields. */
#define MESSAGE_TRIP(kind, op, input, output, size) do {                      \
    ROUND_TRIP(kind, input, output, size);                                    \
    uint8_t frame[128];                                                       \
    n2t_header hdr = {(size), N2T_OP_##op, 0, 0}, parsed;                      \
    const int full = (int)N2T_HEADER_SIZE + (size);                           \
    CHECK((size_t)full + 1 <= sizeof frame);                                  \
    CHECK(n2t_encode_header(frame, sizeof frame, &hdr) == (int)N2T_HEADER_SIZE); \
    memcpy(frame + N2T_HEADER_SIZE, buf, (size) + 1);                         \
    CHECK(n2t_decode_header(&parsed, frame, full - 1) ==                       \
          ((size) ? (int)N2T_HEADER_SIZE : -ENOBUFS));                        \
    if ((size) != 0) CHECK(parsed.payload_len == (size));                     \
    /* Declare a spurious trailing byte. All fixtures are below 255 bytes. */ \
    frame[0]++;                                                               \
    CHECK(n2t_decode_header(&parsed, frame, full + 1) == (int)N2T_HEADER_SIZE); \
    CHECK(parsed.opcode == N2T_OP_##op && parsed.payload_len == (size) + 1u); \
    n2t_##kind extra;                                                         \
    CHECK(n2t_decode_##kind(&extra, frame + N2T_HEADER_SIZE, parsed.payload_len) \
          == (int)parsed.payload_len - 1);                                    \
} while (0)

static void test_headers(void)
{
    _Alignas(uint64_t) uint8_t storage[16] = {0};
    uint8_t *buf = storage + 1;
    const uint8_t expected[] = {
        0x56, 0x34, 0x12, 0x00, 0x03, 0x05, 0x08, 0x40, 0xef, 0xcd, 0xab, 0x89
    };
    n2t_header h = {0x123456, N2T_OP_EVENT_PUBLISH, 0x4008, 0x89abcdef}, out;
    CHECK(N2T_HEADER_SIZE == sizeof expected);
    CHECK(N2T_MAX_PAYLOAD_LEN == 16777216u);
    ROUND_TRIP(header, h, out, 12);
    CHECK(storage[0] == 0 && memcmp(buf, expected, sizeof expected) == 0);
    CHECK(out.payload_len == h.payload_len && out.opcode == h.opcode);
    CHECK(out.flags == h.flags && out.target_id == h.target_id);
    CHECK(n2t_encode_header(NULL, 12, &h) == -EINVAL);
    CHECK(n2t_encode_header(buf, 12, NULL) == -EINVAL);
    CHECK(n2t_decode_header(NULL, buf, 12) == -EINVAL);
    CHECK(n2t_decode_header(&out, NULL, 12) == -EINVAL);

    h.payload_len = N2T_MAX_PAYLOAD_LEN;
    ROUND_TRIP(header, h, out, 12);
    CHECK(out.payload_len == N2T_MAX_PAYLOAD_LEN);
    buf[0] = 1;
    CHECK(n2t_decode_header(&out, buf, 12) == -EMSGSIZE);
    h.payload_len++;
    CHECK(n2t_encode_header(buf, 12, &h) == -EMSGSIZE);
    h.payload_len = 0;
    h.flags = N2T_FLAG_COMPRESSED_LZ4;
    ROUND_TRIP(header, h, out, 12);
    CHECK(out.payload_len == 0 && out.flags == h.flags);
    h.flags |= N2T_FLAG_COMPRESSED_ZSTD;
    buf[6] = 3;
    CHECK(n2t_decode_header(&out, buf, 12) == -EINVAL);
    CHECK(n2t_encode_header(buf, 12, &h) == -EINVAL);

    n2t_draw_header draw = {0x1234, N2T_MAX_PAYLOAD_LEN - 6}, decoded;
    const uint8_t wire[] = {0x34, 0x12, 0xfa, 0xff, 0xff, 0};
    CHECK(N2T_DRAW_HEADER_SIZE == sizeof wire);
    ROUND_TRIP(draw_header, draw, decoded, 6);
    CHECK(memcmp(buf, wire, sizeof wire) == 0);
    CHECK(decoded.opcode == draw.opcode && decoded.body_len == draw.body_len);
    draw.body_len++;
    buf[2]++;
    CHECK(n2t_encode_draw_header(buf, 6, &draw) == -EMSGSIZE);
    CHECK(n2t_decode_draw_header(&decoded, buf, 6) == -EMSGSIZE);
}

static void test_control(void)
{
    uint8_t buf[64];
    n2t_hello hello = {N2T_MAGIC_U32, 1, 0, UINT64_C(0xfedcba9876543210),
                       N2T_CLIENT_ROLE_PLUGIN, {NULL, 0}}, got;
    const uint8_t wire[] = {
        'N', '2', 'T', '0', 1, 0, 0, 0, 0x10, 0x32, 0x54, 0x76,
        0x98, 0xba, 0xdc, 0xfe, 1, 0, 0, 0, 0
    };
    MESSAGE_TRIP(hello, HELLO, hello, got, 21);
    BAD_PREFIX(hello, got, 17, 21);
    CHECK(got.role == N2T_CLIENT_ROLE_PLUGIN);
    CHECK(memcmp(buf, wire, sizeof wire) == 0);
    CHECK(got.magic == hello.magic && got.major == 1 && got.minor == 0);
    CHECK(got.caps == hello.caps && got.name.len == 0);
    buf[0] = 0;
    hello.magic = 0;
    CHECK(n2t_decode_hello(&got, buf, 21) == -EINVAL);
    CHECK(n2t_encode_hello(buf, sizeof buf, &hello) == -EINVAL);

    n2t_hello_ack ack = {N2T_MAGIC_U32, 1, 0, N2T_CAP_SHM,
                         N2T_CLIENT_ROLE_VIEWER, 0x12345678}, accepted;
    const uint8_t ack_wire[] = {
        'N', '2', 'T', '0', 1, 0, 0, 0, 4, 0, 0, 0, 0, 0, 0, 0,
        2, 0x78, 0x56, 0x34, 0x12
    };
    MESSAGE_TRIP(hello_ack, HELLO_ACK, ack, accepted, 21);
    CHECK(!memcmp(buf, ack_wire, sizeof ack_wire));
    CHECK(accepted.magic == ack.magic && accepted.major == 1 && accepted.minor == 0);
    CHECK(accepted.caps == ack.caps && accepted.role == ack.role);
    CHECK(accepted.client_id == ack.client_id);
    buf[0] = 0;
    ack.magic = 0;
    CHECK(n2t_decode_hello_ack(&accepted, buf, 21) == -EINVAL);
    CHECK(n2t_encode_hello_ack(buf, 21, &ack) == -EINVAL);

    n2t_ping ping = {UINT64_C(0x123456789abcdef0)}, query;
    MESSAGE_TRIP(ping, PING, ping, query, 8);
    CHECK(query.nonce == ping.nonce);
    n2t_pong pong = {query.nonce}, response;
    MESSAGE_TRIP(pong, PONG, pong, response, 8);
    CHECK(response.nonce == ping.nonce);

    n2t_capabilities caps = {N2T_CAP_SHM | N2T_CAP_DRAW_LIST, 65536}, advertised;
    MESSAGE_TRIP(capabilities, CAPABILITIES, caps, advertised, 12);
    CHECK(advertised.caps == caps.caps && advertised.max_payload_len == 65536);

    n2t_error err = {INT32_MIN, N2T_OP_SESSION_ATTACH, {"bad", 3}}, failure;
    MESSAGE_TRIP(error, ERROR, err, failure, 13);
    BAD_PREFIX(error, failure, 6, 13);
    CHECK(failure.code == INT32_MIN && failure.failed_opcode == err.failed_opcode);
    CHECK(failure.message.len == 3 && !memcmp(failure.message.data, "bad", 3));
}

static void test_lifecycle(void)
{
    uint8_t buf[64], record[16];
    n2t_session_create create = {42, {"dev", 3}}, session_reply;
    MESSAGE_TRIP(session_create, SESSION_CREATE, create, session_reply, 11);
    BAD_PREFIX(session_create, session_reply, 4, 11);
    CHECK(session_reply.session_id == 42 && session_reply.name.len == 3);
    CHECK(!memcmp(session_reply.name.data, "dev", 3));
    n2t_session_attach attach = {1}, attached;
    MESSAGE_TRIP(session_attach, SESSION_ATTACH, attach, attached, 1);
    CHECK(attached.read_only == 1);
    n2t_session_detach detach = {0}, detached;
    MESSAGE_TRIP(session_detach, SESSION_DETACH, detach, detached, 0);

    n2t_session_list list = {0}, request;
    MESSAGE_TRIP(session_list, SESSION_LIST, list, request, 0);

    n2t_session_info session = {42, {"dev", 3}, 7}, info;
    CHECK(n2t_encode_session_info(record, sizeof record, &session) == 15);
    n2t_session_list_reply reply = {{record, 15}}, result;
    MESSAGE_TRIP(session_list_reply, SESSION_LIST_REPLY, reply, result, 19);
    BAD_PREFIX(session_list_reply, result, 0, 19);
    CHECK(result.sessions.data == buf + 4 && result.sessions.len == 15);
    CHECK(!memcmp(result.sessions.data, record, 15));
    CHECK(n2t_decode_session_info(&info, result.sessions.data, 14) == -ENOBUFS);
    CHECK(n2t_decode_session_info(&info, result.sessions.data, 15) == 15);
    CHECK(info.session_id == 42 && info.clients == 7);
    CHECK(info.name.len == 3 && !memcmp(info.name.data, "dev", 3));

    n2t_surface_create surface = {12, 1024, 768, 1.25f}, created;
    MESSAGE_TRIP(surface_create, SURFACE_CREATE, surface, created, 16);
    CHECK(created.surface_id == 12 && created.width == 1024);
    CHECK(created.height == 768 && created.scale == 1.25f);

    n2t_surface_configure config = {640, 480, 1.5f}, configured;
    MESSAGE_TRIP(surface_configure, SURFACE_CONFIGURE, config, configured, 12);
    CHECK(configured.width == 640 && configured.height == 480 && configured.scale == 1.5f);
    n2t_surface_title title = {{"demo", 4}}, named;
    MESSAGE_TRIP(surface_title, SURFACE_TITLE, title, named, 8);
    BAD_PREFIX(surface_title, named, 0, 8);
    CHECK(named.title.len == 4 && !memcmp(named.title.data, "demo", 4));
    n2t_surface_attach join = {0}, joined;
    MESSAGE_TRIP(surface_attach, SURFACE_ATTACH, join, joined, 0);
    n2t_surface_detach leave = {0}, left;
    MESSAGE_TRIP(surface_detach, SURFACE_DETACH, leave, left, 0);
    n2t_surface_destroy destroy = {0}, destroyed;
    MESSAGE_TRIP(surface_destroy, SURFACE_DESTROY, destroy, destroyed, 0);
}

static void test_rendering(void)
{
    uint8_t buf[64];
    const uint8_t pixels[] = {0, 0x80, 0xff, 1};
    n2t_raster_tile tile = {-10, 20, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4,
                            {pixels, sizeof pixels}}, decoded;
    MESSAGE_TRIP(raster_tile, RASTER_TILE, tile, decoded, 30);
    BAD_PREFIX(raster_tile, decoded, 22, 30);
    CHECK(decoded.x == -10 && decoded.y == 20 && decoded.w == 1 && decoded.h == 1);
    CHECK(decoded.format == tile.format && decoded.stride == 4);
    CHECK(decoded.pixels.len == 4 && decoded.pixels.data == buf + 26);
    CHECK(!memcmp(decoded.pixels.data, pixels, 4));
    tile.format = N2T_PIXEL_FORMAT_RGB8;
    tile.stride = tile.pixels.len = 3;
    MESSAGE_TRIP(raster_tile, RASTER_TILE, tile, decoded, 29);
    CHECK(decoded.format == tile.format && decoded.stride == 3 && decoded.pixels.len == 3);
    CHECK(!memcmp(decoded.pixels.data, pixels, 3));

    n2t_h264_frame video = {UINT64_MAX, 42, 1920, 1080, {pixels, sizeof pixels}}, frame;
    MESSAGE_TRIP(h264_frame, H264_FRAME, video, frame, 32);
    BAD_PREFIX(h264_frame, frame, 24, 32);
    CHECK(frame.sequence == UINT64_MAX && frame.base_sequence == 42 && frame.width == 1920 && frame.height == 1080);
    CHECK(frame.packet.data == buf + 28 && frame.packet.len == sizeof pixels);
    n2t_h264_failed failed = {video.sequence, 1920, 1080}, feedback;
    MESSAGE_TRIP(h264_failed, H264_FAILED, failed, feedback, 16);
    CHECK(feedback.sequence == UINT64_MAX && feedback.width == 1920 && feedback.height == 1080);

    n2t_shm_attach attach = {17, UINT64_C(0x100000000), 8192, 64, 32, 256,
                             N2T_PIXEL_FORMAT_BGRA8}, attached;
    MESSAGE_TRIP(shm_attach, SHM_ATTACH, attach, attached, 34);
    CHECK(attached.buffer_id == 17 && attached.offset == attach.offset && attached.size == 8192);
    CHECK(attached.width == 64 && attached.height == 32 && attached.stride == 256);
    CHECK(attached.format == attach.format);
    n2t_shm_damage damage = {17, 1, 2, 30, 20, UINT64_MAX}, dirty;
    MESSAGE_TRIP(shm_damage, SHM_DAMAGE, damage, dirty, 28);
    CHECK(dirty.buffer_id == 17 && dirty.x == 1 && dirty.y == 2);
    CHECK(dirty.w == 30 && dirty.h == 20 && dirty.sequence == UINT64_MAX);
    n2t_frame_commit commit = {dirty.sequence}, committed;
    MESSAGE_TRIP(frame_commit, FRAME_COMMIT, commit, committed, 8);
    CHECK(committed.sequence == dirty.sequence);
    n2t_shm_release release = {17}, released;
    MESSAGE_TRIP(shm_release, SHM_RELEASE, release, released, 4);
    CHECK(released.buffer_id == 17);

    n2t_frame_ack ack = {UINT64_MAX, 3}, got;
    MESSAGE_TRIP(frame_ack, FRAME_ACK, ack, got, 12);
    CHECK(got.sequence == UINT64_MAX && got.max_in_flight == 3);
}

static void test_events(void)
{
    uint8_t buf[64];
    n2t_key_event key = {0x70004, N2T_MODIFIER_ALT, N2T_KEY_ACTION_REPEAT}, pressed;
    MESSAGE_TRIP(key_event, KEY_EVENT, key, pressed, 7);
    CHECK(pressed.hid_usage == key.hid_usage && pressed.modifiers == key.modifiers);
    CHECK(pressed.action == key.action);

    n2t_scroll_event scroll = {-2.5f, 1.25f, N2T_MODIFIER_CTRL}, scrolled;
    const uint8_t wire[] = {0, 0, 0x20, 0xc0, 0, 0, 0xa0, 0x3f, 2, 0};
    MESSAGE_TRIP(scroll_event, SCROLL_EVENT, scroll, scrolled, 10);
    CHECK(!memcmp(buf, wire, sizeof wire));
    CHECK(scrolled.dx == -2.5f && scrolled.dy == 1.25f && scrolled.modifiers == scroll.modifiers);

    n2t_resize_event resize = {800, 600, 2.0f}, resized;
    MESSAGE_TRIP(resize_event, RESIZE_EVENT, resize, resized, 12);
    CHECK(resized.width == 800 && resized.height == 600 && resized.scale == 2.0f);
    n2t_focus_event focus = {1}, focused;
    MESSAGE_TRIP(focus_event, FOCUS_EVENT, focus, focused, 1);
    CHECK(focused.focused == 1);

    n2t_pointer_event event = {-2.5f, NAN, 0x1234, N2T_POINTER_ACTION_PRESS,
                               N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT}, got;
    MESSAGE_TRIP(pointer_event, POINTER_EVENT, event, got, 13);
    CHECK(got.x == -2.5f && isnan(got.y));
    CHECK(!memcmp(&event.y, &got.y, sizeof got.y));
    CHECK(got.button == event.button && got.action == event.action);
    CHECK(got.modifiers == event.modifiers);

    n2t_visibility_event visible = {1}, state;
    MESSAGE_TRIP(visibility_event, VISIBILITY_EVENT, visible, state, 1);
    CHECK(state.visible == 1);

    n2t_text_input text = {{"\xc3\xa9", 2}}, input;
    MESSAGE_TRIP(text_input, TEXT_INPUT, text, input, 6);
    BAD_PREFIX(text_input, input, 0, 6);
    CHECK(input.text.len == 2 && !memcmp(input.text.data, text.text.data, 2));
    text.text.data = NULL;
    CHECK(n2t_encode_text_input(buf, sizeof buf, &text) == -EINVAL);
}

static void test_clipboard(void)
{
    uint8_t buf[64];
    const uint8_t bytes[] = {0, 0xff, 1};
    n2t_string mime = {"text/plain", 10};
    n2t_bytes data = {bytes, sizeof bytes};
    n2t_clipboard_set set = {mime, data}, stored;
    MESSAGE_TRIP(clipboard_set, CLIPBOARD_SET, set, stored, 21);
    BAD_PREFIX(clipboard_set, stored, 0, 21);
    BAD_PREFIX(clipboard_set, stored, 14, 21);
    CHECK(stored.mime.len == 10 && !memcmp(stored.mime.data, mime.data, 10));
    CHECK(stored.data.len == 3 && !memcmp(stored.data.data, bytes, 3));
    n2t_clipboard_get get = {mime}, requested;
    MESSAGE_TRIP(clipboard_get, CLIPBOARD_GET, get, requested, 14);
    BAD_PREFIX(clipboard_get, requested, 0, 14);
    CHECK(requested.mime.len == 10 && !memcmp(requested.mime.data, mime.data, 10));
    n2t_clipboard_data reply = {mime, data}, received;
    MESSAGE_TRIP(clipboard_data, CLIPBOARD_DATA, reply, received, 21);
    BAD_PREFIX(clipboard_data, received, 0, 21);
    BAD_PREFIX(clipboard_data, received, 14, 21);
    CHECK(received.mime.len == 10 && !memcmp(received.mime.data, mime.data, 10));
    CHECK(received.data.len == 3 && !memcmp(received.data.data, bytes, 3));
}

static void test_composition(void)
{
    uint8_t buf[32];
    n2t_compose_embed embed = {74, -1, INT32_MIN, 320, 240, INT16_MIN}, got;
    MESSAGE_TRIP(compose_embed, COMPOSE_EMBED, embed, got, 22);
    CHECK(got.child_id == 74 && got.x == -1 && got.y == INT32_MIN);
    CHECK(got.w == 320 && got.h == 240 && got.z == INT16_MIN);
    CHECK(buf[20] == 0 && buf[21] == 0x80);

    n2t_compose_remove remove_child = {74}, removed;
    MESSAGE_TRIP(compose_remove, COMPOSE_REMOVE, remove_child, removed, 4);
    CHECK(removed.child_id == 74);
    n2t_cursor_presence cursor = {12, 3.5f, 4.25f, 0x123456ff, 1, {"dev", 3}}, seen;
    MESSAGE_TRIP(cursor_presence, CURSOR_PRESENCE, cursor, seen, 24);
    BAD_PREFIX(cursor_presence, seen, 17, 24);
    CHECK(seen.client_id == 12 && seen.x == 3.5f && seen.y == 4.25f);
    CHECK(seen.color == cursor.color && seen.visible == 1);
    CHECK(seen.name.len == 3 && !memcmp(seen.name.data, "dev", 3));

    n2t_share_policy policy = {1, N2T_RESIZE_POLICY_FIXED_SCALED}, shared;
    MESSAGE_TRIP(share_policy, SHARE_POLICY, policy, shared, 2);
    CHECK(shared.read_only == 1 && shared.resize_policy == policy.resize_policy);
}

static void test_pubsub(void)
{
    uint8_t buf[64];
    const uint8_t data[] = {0xff, 0, 1};
    n2t_event_subscribe sub = {{"cwd.changed", 11}}, subscribed;
    MESSAGE_TRIP(event_subscribe, EVENT_SUBSCRIBE, sub, subscribed, 15);
    BAD_PREFIX(event_subscribe, subscribed, 0, 15);
    CHECK(subscribed.topic.len == 11 && !memcmp(subscribed.topic.data, sub.topic.data, 11));
    n2t_event_unsubscribe unsub = {sub.topic}, unsubscribed;
    MESSAGE_TRIP(event_unsubscribe, EVENT_UNSUBSCRIBE, unsub, unsubscribed, 15);
    BAD_PREFIX(event_unsubscribe, unsubscribed, 0, 15);
    CHECK(unsubscribed.topic.len == 11 && !memcmp(unsubscribed.topic.data, sub.topic.data, 11));
    n2t_event_publish event = {{"cwd.changed", 11}, {data, sizeof data}}, got;
    MESSAGE_TRIP(event_publish, EVENT_PUBLISH, event, got, 22);
    BAD_PREFIX(event_publish, got, 0, 22);
    BAD_PREFIX(event_publish, got, 15, 22);
    CHECK(got.topic.len == 11 && got.topic.data == (const char *)buf + 4);
    CHECK(!memcmp(got.topic.data, event.topic.data, 11));
    CHECK(got.payload.len == 3 && got.payload.data == buf + 19);
    CHECK(!memcmp(got.payload.data, data, 3));

    event.payload = (n2t_bytes){NULL, 0};
    MESSAGE_TRIP(event_publish, EVENT_PUBLISH, event, got, 19);
    BAD_PREFIX(event_publish, got, 0, 19);
    BAD_PREFIX(event_publish, got, 15, 19);
    CHECK(got.payload.len == 0 && got.topic.len == 11);
    buf[15] = 1;
    CHECK(n2t_decode_event_publish(&got, buf, 19) == -ENOBUFS);
    memset(buf + 15, 0xff, 4);
    CHECK(n2t_decode_event_publish(&got, buf, 19) == -EMSGSIZE);
    event.payload.len = 1;
    CHECK(n2t_encode_event_publish(buf, sizeof buf, &event) == -EINVAL);
    event.payload.data = data;
    event.payload.len = N2T_MAX_PAYLOAD_LEN - 18;
    CHECK(n2t_encode_event_publish(buf, sizeof buf, &event) == -EMSGSIZE);
}

/* These fixtures have one-byte opcodes and body lengths below 256. */
#define DRAW_TRIP(kind, opcode, input, output, body) do {                     \
    const uint8_t prefix[] = {opcode, 0, body, 0, 0, 0};                      \
    ROUND_TRIP(draw_##kind, input, output, 6 + (body));                       \
    CHECK(!memcmp(buf, prefix, sizeof prefix));                               \
    buf[0] = 0xff;                                                            \
    CHECK(n2t_decode_draw_##kind(&(output), buf, 6 + (body)) == -EINVAL);      \
    buf[0] = (opcode);                                                        \
    buf[2]++;                                                                 \
    CHECK(n2t_decode_draw_##kind(&(output), buf, 7 + (body)) == -EINVAL);      \
    buf[2]--;                                                                 \
} while (0)

static void test_draw_commands(void)
{
    uint8_t buf[128];
    const uint32_t color = 0xabcdef80;
    n2t_draw_fill_rect fill = {-1, 2, 3, 4, color}, rect;
    DRAW_TRIP(fill_rect, 1, fill, rect, 20);
    CHECK(rect.x == -1 && rect.y == 2 && rect.w == 3 && rect.h == 4);
    CHECK(rect.color == color);

    n2t_draw_rounded_rect rounded = {1, -2, 32, 48, 3.5f, color}, rr;
    DRAW_TRIP(rounded_rect, 2, rounded, rr, 24);
    CHECK(rr.x == 1 && rr.y == -2 && rr.w == 32 && rr.h == 48);
    CHECK(rr.radius == 3.5f && rr.color == color);

    n2t_draw_line line = {-1.5f, 2, 3, -4, 0.5f, color}, segment;
    DRAW_TRIP(line, 3, line, segment, 24);
    CHECK(segment.x1 == -1.5f && segment.y1 == 2 && segment.x2 == 3);
    CHECK(segment.y2 == -4 && segment.width == 0.5f && segment.color == color);

    uint8_t cells[20];
    n2t_cell cell = {1, 2, color, 0xff, N2T_CELL_STYLE_BOLD, {"A", 1}}, decoded;
    CHECK(n2t_encode_cell(cells, sizeof cells, &cell) == 19);
    n2t_draw_cell_grid_delta delta = {-3, 5, 8, 16, {cells, 19}}, grid;
    DRAW_TRIP(cell_grid_delta, 4, delta, grid, 35);
    CHECK(grid.x == -3 && grid.y == 5 && grid.cell_w == 8 && grid.cell_h == 16);
    CHECK(grid.cells.len == 19 && grid.cells.data == buf + 22);
    CHECK(n2t_decode_cell(&decoded, grid.cells.data, grid.cells.len) == 19);
    CHECK(decoded.col == 1 && decoded.row == 2 && decoded.fg == color);
    CHECK(decoded.bg == 0xff && decoded.style == cell.style);
    CHECK(decoded.grapheme.len == 1 && decoded.grapheme.data[0] == 'A');

    n2t_draw_text_run text = {1, -2, 7, 12.5f, color, {"abc", 3}}, run;
    DRAW_TRIP(text_run, 5, text, run, 27);
    CHECK(run.x == 1 && run.y == -2 && run.font_id == 7);
    CHECK(run.size == 12.5f && run.color == color);
    CHECK(run.text.len == 3 && !memcmp(run.text.data, "abc", 3));
    buf[2] = 26;
    CHECK(n2t_decode_draw_text_run(&run, buf, 33) == -ENOBUFS);

    n2t_draw_blit_surface blit = {9, -1, 2, 3, -4, 50, 60}, copy;
    DRAW_TRIP(blit_surface, 6, blit, copy, 28);
    CHECK(copy.source_id == 9 && copy.src_x == -1 && copy.src_y == 2);
    CHECK(copy.x == 3 && copy.y == -4 && copy.w == 50 && copy.h == 60);

    n2t_draw_clip_push push = {-4, 6, 8, 10}, clip;
    DRAW_TRIP(clip_push, 7, push, clip, 16);
    CHECK(clip.x == -4 && clip.y == 6 && clip.w == 8 && clip.h == 10);

    n2t_draw_clip_pop pop = {0}, popped;
    DRAW_TRIP(clip_pop, 8, pop, popped, 0);

    n2t_draw_clear clear = {color}, background;
    DRAW_TRIP(clear, 9, clear, background, 4);
    CHECK(background.color == color);
    buf[2] = 3;
    CHECK(n2t_decode_draw_clear(&background, buf, 10) == -EINVAL);
    memset(buf + 2, 0xff, 4);
    CHECK(n2t_decode_draw_clear(&background, buf, 10) == -EMSGSIZE);
}

static void test_draw_list(void)
{
    uint8_t buf[64], commands[28];
    n2t_draw_clip_push push = {1, 2, 3, 4}, clip;
    n2t_draw_clip_pop pop = {0}, popped;
    CHECK(n2t_encode_draw_clip_push(commands, 22, &push) == 22);
    CHECK(n2t_encode_draw_clip_pop(commands + 22, 6, &pop) == 6);
    n2t_draw_list list = {{commands, sizeof commands}}, got;
    MESSAGE_TRIP(draw_list, DRAW_LIST, list, got, 32);
    BAD_PREFIX(draw_list, got, 0, 32);
    CHECK(got.commands.len == 28 && got.commands.data == buf + 4);
    CHECK(!memcmp(got.commands.data, commands, sizeof commands));
    int used = n2t_decode_draw_clip_push(&clip, got.commands.data, got.commands.len);
    CHECK(used == 22 && clip.x == 1 && clip.y == 2 && clip.w == 3 && clip.h == 4);
    CHECK(n2t_decode_draw_clip_pop(&popped, got.commands.data + used,
                                   got.commands.len - used) == 6);
}

static void test_payload_limit(void)
{
    const size_t limit = N2T_MAX_PAYLOAD_LEN;
    uint8_t *buf = malloc(limit + 1);
    uint8_t *data = malloc(limit);
    CHECK(buf && data);
    memset(data, 'a', limit);
    buf[limit] = 0xa5;

    n2t_text_input text = {{(const char *)data, N2T_MAX_PAYLOAD_LEN - 4}}, decoded;
    CHECK(n2t_encode_text_input(buf, limit - 1, &text) == -ENOBUFS);
    CHECK(n2t_encode_text_input(buf, limit, &text) == (int)limit);
    CHECK(buf[limit] == 0xa5);
    CHECK(n2t_decode_text_input(&decoded, buf, limit - 1) == -ENOBUFS);
    CHECK(n2t_decode_text_input(&decoded, buf, limit) == (int)limit);
    CHECK(decoded.text.len == text.text.len && !memcmp(decoded.text.data, data, text.text.len));
    text.text.len++;
    CHECK(n2t_encode_text_input(buf, limit + 1, &text) == -EMSGSIZE);
    buf[0]++;
    CHECK(n2t_decode_text_input(&decoded, buf, limit + 1) == -EMSGSIZE);

    /* Both prefixes and the topic count against the same payload budget. */
    n2t_event_publish event = {{"abc", 3}, {data, N2T_MAX_PAYLOAD_LEN - 11}}, got;
    CHECK(n2t_encode_event_publish(buf, limit, &event) == (int)limit);
    CHECK(buf[limit] == 0xa5);
    CHECK(n2t_decode_event_publish(&got, buf, limit) == (int)limit);
    CHECK(got.topic.len == 3 && !memcmp(got.topic.data, "abc", 3));
    CHECK(got.payload.len == event.payload.len && !memcmp(got.payload.data, data, got.payload.len));
    event.payload.len++;
    CHECK(n2t_encode_event_publish(buf, limit + 1, &event) == -EMSGSIZE);
    buf[7]++;
    CHECK(n2t_decode_event_publish(&got, buf, limit + 1) == -EMSGSIZE);
    event.payload.len = UINT32_MAX;
    CHECK(n2t_encode_event_publish(buf, limit, &event) == -EMSGSIZE);
    free(data);
    free(buf);
}

static void test_opcode_names(void)
{
#define OP(value, name) do {                                                  \
    CHECK(N2T_OP_##name == (value));                                          \
    CHECK(strcmp(n2t_opcode_name(value), #name) == 0);                         \
} while (0)
    OP(0x0001, HELLO);
    OP(0x0002, HELLO_ACK);
    OP(0x0003, PING);
    OP(0x0004, PONG);
    OP(0x0005, ERROR);
    OP(0x0006, CAPABILITIES);
    OP(0x0101, SESSION_CREATE);
    OP(0x0102, SESSION_LIST);
    OP(0x0103, SESSION_LIST_REPLY);
    OP(0x0104, SESSION_ATTACH);
    OP(0x0105, SESSION_DETACH);
    OP(0x0110, SURFACE_CREATE);
    OP(0x0111, SURFACE_DESTROY);
    OP(0x0112, SURFACE_CONFIGURE);
    OP(0x0113, SURFACE_TITLE);
    OP(0x0114, SURFACE_ATTACH);
    OP(0x0115, SURFACE_DETACH);
    OP(0x0201, DRAW_LIST);
    OP(0x0202, RASTER_TILE);
    OP(0x0203, SHM_ATTACH);
    OP(0x0204, FRAME_COMMIT);
    OP(0x0205, FRAME_ACK);
    OP(0x0206, SHM_DAMAGE);
    OP(0x0207, SHM_RELEASE);
    OP(0x0208, GPU_LINK);
    OP(0x0209, GPU_READY);
    OP(0x020a, GPU_RETIRED);
    OP(0x020b, H264_FRAME);
    OP(0x020c, H264_FAILED);
    OP(0x0301, KEY_EVENT);
    OP(0x0302, TEXT_INPUT);
    OP(0x0303, POINTER_EVENT);
    OP(0x0304, SCROLL_EVENT);
    OP(0x0305, RESIZE_EVENT);
    OP(0x0306, FOCUS_EVENT);
    OP(0x0307, CLIPBOARD_SET);
    OP(0x0308, CLIPBOARD_GET);
    OP(0x0309, CLIPBOARD_DATA);
    OP(0x030a, VISIBILITY_EVENT);
    OP(0x030b, KEYMAP);
    OP(0x0401, COMPOSE_EMBED);
    OP(0x0402, COMPOSE_REMOVE);
    OP(0x0403, SHARE_POLICY);
    OP(0x0404, CURSOR_PRESENCE);
    OP(0x0501, EVENT_SUBSCRIBE);
    OP(0x0502, EVENT_UNSUBSCRIBE);
    OP(0x0503, EVENT_PUBLISH);
#undef OP
    CHECK(!strcmp(n2t_opcode_name(0), "UNKNOWN"));
    CHECK(!strcmp(n2t_opcode_name(0x0106), "UNKNOWN"));
    CHECK(!strcmp(n2t_opcode_name(UINT16_MAX), "UNKNOWN"));
}

int main(void)
{
    test_headers();
    test_control();
    test_lifecycle();
    test_rendering();
    test_events();
    test_clipboard();
    test_composition();
    test_pubsub();
    test_draw_commands();
    test_draw_list();
    test_payload_limit();
    test_opcode_names();
    puts("protocol tests passed");
    return 0;
}
