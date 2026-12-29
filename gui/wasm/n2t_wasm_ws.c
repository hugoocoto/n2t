#include "n2t_wasm_ws.h"
#include "n2t_keymap.h"
#include <errno.h>

static bool valid_ws_flags(const n2t_header *h)
{
    return !(h->flags & N2T_FLAG_HAS_FD) && (h->opcode != N2T_OP_DRAW_LIST || !h->flags) &&
           !!(h->flags & N2T_FLAG_END_OF_FRAME) == (h->opcode == N2T_OP_FRAME_COMMIT);
}

int n2t_wasm_ws_message(n2t_frame_reader *rx, const uint8_t *data, size_t len)
{
    n2t_header h;
    if (n2t_decode_header(&h, data, len) < 0 || h.payload_len != len - N2T_HEADER_SIZE ||
        !valid_ws_flags(&h)) return -EPROTO;
    return n2t_frame_reader_feed(rx, data, len);
}

#ifndef __EMSCRIPTEN__
int n2t_wasm_ws_open(n2t_client **out, const char *url, enum n2t_client_role role, uint64_t caps)
{
    (void)url;
    (void)role;
    (void)caps;
    if (out) *out = NULL;
    return -ENOTSUP;
}

int n2t_wasm_ws_ready(n2t_client *client)
{
    (void)client;
    return -ENOTSUP;
}
#else
#include <emscripten/websocket.h>
#include <stdlib.h>
#include <string.h>

/* The browser owns RFC 6455 framing. Only the message callback touches
 * incoming bytes, on the same thread as the SDL callbacks. */
struct n2t_client {
    EMSCRIPTEN_WEBSOCKET_T socket;
    n2t_frame_reader rx;
    uint64_t received_bytes;
    n2t_frame_writer tx;
    n2t_client_info info;
    double deadline;
    int error;
    bool ready;
};

static bool receive(int type, const EmscriptenWebSocketMessageEvent *e, void *ctx)
{
    (void)type;
    n2t_client *c = ctx;
    if (!c->error)
        c->error = e->isText ? -EPROTO : n2t_wasm_ws_message(&c->rx, e->data, e->numBytes);
    return true;
}

void n2t_client_destroy(n2t_client *c)
{
    if (!c) return;
    if (c->socket > 0) {
        emscripten_websocket_close(c->socket, 1000, NULL);
        emscripten_websocket_delete(c->socket);
    }
    n2t_frame_reader_free(&c->rx);
    n2t_frame_writer_free(&c->tx);
    free(c);
}

int n2t_client_flush(n2t_client *c, int timeout)
{
    if (timeout) return -ENOTSUP;
    if (c->error) return c->error;
    unsigned short state;
    if (emscripten_websocket_get_ready_state(c->socket, &state) || state > 1)
        return -ECONNRESET;
    if (!state) return -EAGAIN;
    n2t_buf *b = &c->tx.buf;
    while (b->len) {
        size_t pending;
        if (emscripten_websocket_get_buffered_amount(c->socket, &pending)) return -EIO;
        if (pending >= 1024 * 1024) return -EAGAIN;
        /* The server requires exactly one frame per binary message. */
        n2t_header h;
        if (n2t_decode_header(&h, n2t_buf_peek(b), b->len) < 0) return -EPROTO;
        size_t n = N2T_HEADER_SIZE + h.payload_len;
        if (n > b->len) return -EPROTO;
        if (emscripten_websocket_send_binary(c->socket, b->data + b->off, n)) return -EIO;
        n2t_buf_consume(b, n);
    }
    return 0;
}

int n2t_client_poll_frame(n2t_client *c, n2t_header *h, const uint8_t **p, size_t *len, int *fd)
{
    *fd = -1;
    int rc = n2t_frame_reader_pop(&c->rx, h, p, len);
    if (rc == 1) c->received_bytes += N2T_HEADER_SIZE + *len;
    if (rc == 1 && (!valid_ws_flags(h) || *len > c->info.max_payload_len))
        return -EPROTO;
    return rc;
}

int n2t_client_step(n2t_client *c, int timeout)
{
    int rc = n2t_client_flush(c, timeout);
    if (rc && rc != -EAGAIN) return rc;
    n2t_header h;
    n2t_buf *b = &c->rx.buf;
    return b->len >= N2T_HEADER_SIZE && n2t_decode_header(&h, n2t_buf_peek(b), b->len) >= 0 &&
           b->len >= N2T_HEADER_SIZE + h.payload_len;
}

static int queue(n2t_client *c, uint16_t op, uint32_t id, const uint8_t *p, int n)
{
    if (n < 0) return n;
    if ((uint32_t)n > c->info.max_payload_len) return -EMSGSIZE;
    return n2t_frame_writer_append(&c->tx, op, 0, id, p, n);
}

int n2t_wasm_ws_open(n2t_client **out, const char *url, enum n2t_client_role role, uint64_t caps)
{
    if (!out || !url) return -EINVAL;
    *out = NULL;
    if (!emscripten_websocket_is_supported()) return -ENOTSUP;
    n2t_client *c = calloc(1, sizeof *c);
    if (!c) return -ENOMEM;
    c->info.role = role;
    c->info.caps = caps & ~(uint64_t)N2T_CAP_SHM;
    c->info.max_payload_len = N2T_MAX_PAYLOAD_LEN;
    c->deadline = emscripten_get_now() + 10000;
    EmscriptenWebSocketCreateAttributes attr = {.url = url, .createOnMainThread = true};
    c->socket = emscripten_websocket_new(&attr);
    int rc = n2t_frame_reader_init(&c->rx, 64u << 20);
    if (!rc) rc = n2t_frame_writer_init(&c->tx, 32u << 20);
    if (c->socket <= 0 || emscripten_websocket_set_onmessage_callback(c->socket, c, receive))
        rc = -EIO;
    n2t_hello hello = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR,
                       c->info.caps, role, {"n2t-gui", 7}};
    uint8_t buf[64];
    if (!rc) rc = queue(c, N2T_OP_HELLO, 0, buf, n2t_encode_hello(buf, sizeof buf, &hello));
    if (rc) n2t_client_destroy(c);
    else *out = c;
    return rc;
}

int n2t_wasm_ws_ready(n2t_client *c)
{
    if (c->ready) return 1;
    if (emscripten_get_now() > c->deadline) return -ETIMEDOUT;
    int rc = n2t_client_flush(c, 0);
    if (rc) return rc == -EAGAIN ? 0 : rc;
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    rc = n2t_client_poll_frame(c, &h, &p, &len, &fd);
    if (rc <= 0) return rc;
    if (h.target_id) return -EPROTO;
    if (!c->info.client_id) {
        n2t_hello_ack ack;
        uint64_t render = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE;
        if (h.opcode != N2T_OP_HELLO_ACK || n2t_decode_hello_ack(&ack, p, len) != (int)len ||
            ack.magic != N2T_MAGIC_U32 || ack.major != N2T_VERSION_MAJOR ||
            ack.minor > N2T_VERSION_MINOR || !ack.client_id || ack.role != c->info.role ||
            ((ack.caps & N2T_CAP_DESKTOP_OUTPUT) && (ack.minor < 2 || (ack.caps & render) != render)) ||
            (ack.caps & ~c->info.caps)) return -EPROTO;
        c->info.client_id = ack.client_id;
        c->info.minor = ack.minor;
        c->info.caps = ack.caps;
        n2t_capabilities m = {ack.caps, N2T_MAX_PAYLOAD_LEN};
        uint8_t buf[12];
        return queue(c, N2T_OP_CAPABILITIES, 0, buf, n2t_encode_capabilities(buf, sizeof buf, &m));
    }
    n2t_capabilities m;
    if (h.opcode != N2T_OP_CAPABILITIES || n2t_decode_capabilities(&m, p, len) != (int)len ||
        m.caps != c->info.caps || m.max_payload_len < 10 ||
        ((m.caps & N2T_CAP_DESKTOP_OUTPUT) && m.max_payload_len < 65536)) return -EPROTO;
    if (m.max_payload_len < c->info.max_payload_len) c->info.max_payload_len = m.max_payload_len;
    c->ready = true;
    return 1;
}

/* Only the nonblocking viewer requests used by main.c are needed here. */
#define SEND(op, type, msg) \
    uint8_t buf[32]; \
    return queue(c, N2T_OP_##op, id, buf, n2t_encode_##type(buf, sizeof buf, msg))

uint64_t n2t_client_received_bytes(const n2t_client *c)
{
    return c->received_bytes;
}

const n2t_client_info *n2t_client_get_info(const n2t_client *c)
{
    return &c->info;
}

int n2t_client_ping(n2t_client *c, uint64_t nonce)
{
    uint32_t id = 0;
    SEND(PING, ping, &(n2t_ping){nonce});
}

int n2t_client_desktop_output_size(n2t_client *c, const n2t_desktop_output_size *m)
{
    uint32_t id = 0;
    SEND(DESKTOP_OUTPUT_SIZE, desktop_output_size, m);
}

int n2t_client_desktop_input(n2t_client *c, const n2t_desktop_input *m)
{
    size_t size = 22 + m->body.len;
    uint8_t *buf = malloc(size);
    if (!buf) return -ENOMEM;
    int rc = queue(c, N2T_OP_DESKTOP_INPUT, 0, buf, n2t_encode_desktop_input(buf, size, m));
    free(buf);
    return rc;
}

int n2t_client_session_list(n2t_client *c)
{
    return queue(c, N2T_OP_SESSION_LIST, 0, NULL, 0);
}
int n2t_client_session_attach(n2t_client *c, uint32_t id, bool ro)
{
    n2t_session_attach m = {ro};
    SEND(SESSION_ATTACH, session_attach, &m);
}
int n2t_client_session_detach(n2t_client *c, uint32_t id)
{
    return queue(c, N2T_OP_SESSION_DETACH, id, NULL, 0);
}
int n2t_client_surface_attach(n2t_client *c, uint32_t id)
{
    return queue(c, N2T_OP_SURFACE_ATTACH, id, NULL, 0);
}
int n2t_client_frame_ack(n2t_client *c, uint32_t id, uint64_t seq, uint32_t limit)
{
    n2t_frame_ack m = {seq, limit};
    SEND(FRAME_ACK, frame_ack, &m);
}
int n2t_client_send_keymap(n2t_client *c, uint32_t id, const n2t_keymap *map)
{
    uint8_t buf[4 + N2T_LAYOUT_BYTES];
    return queue(c, N2T_OP_KEYMAP, id, buf, n2t_encode_keymap(buf, sizeof buf, map));
}
int n2t_client_send_key(n2t_client *c, uint32_t id, const n2t_key_event *key)
{
    SEND(KEY_EVENT, key_event, key);
}
int n2t_client_send_pointer(n2t_client *c, uint32_t id, const n2t_pointer_event *pointer)
{
    SEND(POINTER_EVENT, pointer_event, pointer);
}
int n2t_client_send_scroll(n2t_client *c, uint32_t id, const n2t_scroll_event *scroll)
{
    SEND(SCROLL_EVENT, scroll_event, scroll);
}
int n2t_client_send_resize(n2t_client *c, uint32_t id, uint32_t w, uint32_t h, float scale)
{
    n2t_resize_event m = {w, h, scale};
    SEND(RESIZE_EVENT, resize_event, &m);
}
int n2t_client_send_focus(n2t_client *c, uint32_t id, bool focused)
{
    n2t_focus_event m = {focused};
    SEND(FOCUS_EVENT, focus_event, &m);
}
int n2t_client_clipboard_get(n2t_client *c, uint32_t id, const char *mime)
{
    size_t len = strlen(mime);
    if (c->info.max_payload_len < 4 || len > c->info.max_payload_len - 4) return -EMSGSIZE;
    n2t_clipboard_get m = {{mime, len}};
    size_t size = 4 + len;
    uint8_t *buf = malloc(size);
    if (!buf) return -ENOMEM;
    int rc = queue(c, N2T_OP_CLIPBOARD_GET, id, buf, n2t_encode_clipboard_get(buf, size, &m));
    free(buf);
    return rc;
}
#undef SEND

int n2t_client_send_text(n2t_client *c, uint32_t id, const char *text)
{
    size_t size = 4 + strlen(text);
    n2t_text_input m = {{text, size - 4}};
    uint8_t *buf = malloc(size);
    if (!buf) return -ENOMEM;
    int rc = queue(c, N2T_OP_TEXT_INPUT, id, buf, n2t_encode_text_input(buf, size, &m));
    free(buf);
    return rc;
}

int n2t_client_clipboard_set(n2t_client *c, uint32_t id, const char *mime, n2t_bytes data)
{
    n2t_clipboard_set m = {{mime, strlen(mime)}, data};
    size_t size = 8 + m.mime.len + data.len;
    uint8_t *buf = malloc(size);
    if (!buf) return -ENOMEM;
    int rc = queue(c, N2T_OP_CLIPBOARD_SET, id, buf, n2t_encode_clipboard_set(buf, size, &m));
    free(buf);
    return rc;
}
#endif
