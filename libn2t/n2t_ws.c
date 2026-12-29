#include "n2t_ws.h"
#include <stdio.h>
#include <string.h>

static const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void base64(const uint8_t *p, size_t n, char *out) {
    while (n) {
        size_t k = n < 3 ? n : 3;
        uint32_t v = (uint32_t)p[0] << 16;
        if (k > 1)
            v |= (uint32_t)p[1] << 8;
        if (k > 2)
            v |= p[2];
        *out++ = alphabet[v >> 18];
        *out++ = alphabet[(v >> 12) & 63];
        *out++ = k > 1 ? alphabet[(v >> 6) & 63] : '=';
        *out++ = k > 2 ? alphabet[v & 63] : '=';
        p += k;
        n -= k;
    }
    *out = 0;
}

static bool valid_key(const char *key) {
    if (!key || strlen(key) != 24 || strcmp(key + 22, "==") || !strchr("AQgw", key[21]))
        return false;
    for (int i = 0; i < 21; i++)
        if (!strchr(alphabet, key[i]))
            return false;
    return true;
}

static uint32_t rol(uint32_t v, unsigned n) { return (v << n) | (v >> (32 - n)); }

/* RFC 3174 specialized to the fixed 60-byte WebSocket challenge. */
static void accept_value(const char *key, char out[29]) {
    uint8_t msg[128] = {0}, digest[20];
    memcpy(msg, key, 24);
    memcpy(msg + 24, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 36);
    msg[60] = 0x80;
    msg[126] = 1;
    msg[127] = 0xe0;
    uint32_t h[] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    for (int off = 0; off < 128; off += 64) {
        uint32_t w[80] = {0};
        for (int i = 0; i < 64; i++)
            w[i / 4] = (w[i / 4] << 8) | msg[off + i];
        for (int i = 16; i < 80; i++)
            w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5a827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdc;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6;
            }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    for (int i = 0; i < 20; i++)
        digest[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
    base64(digest, 20, out);
}

static bool visible(const char *s) {
    if (!s || !*s)
        return false;
    for (; *s; s++)
        if (*s < 33 || *s > 126)
            return false;
    return true;
}

static int built(int n, size_t cap, size_t *written) {
    if (n < 0 || (size_t)n >= cap || n > (int)N2T_WS_MAX_HTTP)
        return -1;
    *written = (size_t)n;
    return 0;
}

int n2t_ws_build_client_request(const char *host, const char *path, const uint8_t nonce[16],
                                char key[25], char *out, size_t cap, size_t *written) {
    if (!visible(host) || !visible(path) || *path != '/' || strchr(path, '#') ||
        !nonce || !key || !out || !written || strlen(host) > N2T_WS_MAX_HTTP ||
        strlen(path) > N2T_WS_MAX_HTTP)
        return -1;
    base64(nonce, 16, key);
    return built(
        snprintf(
            out, cap,
            "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"
            "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: %s\r\n\r\n",
            path, host, key),
        cap, written);
}

int n2t_ws_build_accept(const char *key, char *out, size_t cap, size_t *written) {
    if (!valid_key(key) || !out || !written)
        return -1;
    char value[29];
    accept_value(key, value);
    return built(snprintf(out, cap,
                          "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                          "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
                          value),
                 cap, written);
}

static bool equal(const char *s, const char *lower) {
    while (*s) {
        char c = *s++;
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != *lower++)
            return false;
    }
    return !*lower;
}

static char *trim(char *s) {
    s += strspn(s, " \t");
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = 0;
    return s;
}

static bool contains(char *s, const char *token) {
    while (s) {
        char *next = strchr(s, ',');
        if (next)
            *next++ = 0;
        if (equal(trim(s), token))
            return true;
        s = next;
    }
    return false;
}

static bool name_ok(const char *s) {
    if (!*s)
        return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || strchr("!#$%&'*+-.^_`|~", *s)))
            return false;
    return true;
}

/* expected is set only when parsing a server response. */
static int parse(const char *in, size_t len, char *key, const char *expected,
                 size_t *consumed) {
    if (!in || !consumed)
        return -1;
    char buf[N2T_WS_MAX_HTTP + 1];
    size_t n = 0;
    for (;;) {
        if (n == N2T_WS_MAX_HTTP)
            return -1;
        if (n == len)
            return N2T_WS_MORE;
        unsigned char c = in[n];
        if ((c < 32 && c != '\r' && c != '\n' && c != '\t') || c == 127 ||
            (c == '\n' && (!n || in[n - 1] != '\r')) || (n && in[n - 1] == '\r' && c != '\n'))
            return -1;
        buf[n++] = c;
        if (n >= 4 && !memcmp(buf + n - 4, "\r\n\r\n", 4))
            break;
    }
    buf[n] = 0;
    char *line = strstr(buf, "\r\n");
    *line = 0;
    line += 2;
    if (expected) {
        if (strncmp(buf, "HTTP/1.1 101 ", 13))
            return -1;
    } else {
        if (strncmp(buf, "GET /", 5))
            return -1;
        char *space = strchr(buf + 4, ' ');
        if (!space || strcmp(space, " HTTP/1.1"))
            return -1;
        *space = 0;
        if (!visible(buf + 4) || strchr(buf + 4, '#'))
            return -1;
    }
    bool upgrade = false, connection = false, host = false, version = false;
    char *value = NULL;
    while (*line != '\r') {
        char *end = strstr(line, "\r\n");
        *end = 0;
        char *v = strchr(line, ':');
        if (!v)
            return -1;
        *v++ = 0;
        if (!name_ok(line))
            return -1;
        v = trim(v);
        if (equal(line, "upgrade")) {
            if (expected && (upgrade || !equal(v, "websocket")))
                return -1;
            upgrade |= expected || contains(v, "websocket");
        } else if (equal(line, "connection"))
            connection |= contains(v, "upgrade");
        else if (equal(line, "transfer-encoding") ||
                 (equal(line, "content-length") && strcmp(v, "0")))
            return -1;
        else if (!expected && equal(line, "host")) {
            if (host || !visible(v))
                return -1;
            host = true;
        } else if (!expected && equal(line, "sec-websocket-version")) {
            if (version || strcmp(v, "13"))
                return -1;
            version = true;
        } else if (equal(line, expected ? "sec-websocket-accept" : "sec-websocket-key")) {
            if (value)
                return -1;
            value = v;
        } else if (expected && (equal(line, "sec-websocket-extensions") ||
                                equal(line, "sec-websocket-protocol")))
            return -1;
        line = end + 2;
    }
    if (!upgrade || !connection || !value)
        return -1;
    if (expected) {
        if (strcmp(value, expected))
            return -1;
    } else {
        if (!host || !version || !valid_key(value))
            return -1;
        memcpy(key, value, 25);
    }
    *consumed = n;
    return 0;
}

int n2t_ws_parse_upgrade(const char *in, size_t len, char key[25], size_t *consumed) {
    if (!key)
        return -1;
    return parse(in, len, key, NULL, consumed);
}

int n2t_ws_verify_server_accept(const char *in, size_t len, const char *key, size_t *consumed) {
    char expected[29];
    if (!valid_key(key))
        return -1;
    accept_value(key, expected);
    return parse(in, len, NULL, expected, consumed);
}

static int frame_ok(uint8_t op, bool fin, uint64_t n) {
    if (n > N2T_WS_MAX_PAYLOAD)
        return -1;
    switch (op) {
    case N2T_WS_BINARY:
    case N2T_WS_CONTINUATION:
        return 0;
    case N2T_WS_CLOSE:
        if (n == 1)
            return -1;
        /* fall through */
    case N2T_WS_PING:
    case N2T_WS_PONG:
        return fin && n <= 125 ? 0 : -1;
    case 1:
        return N2T_WS_UNSUPPORTED;
    default:
        return -1;
    }
}

static bool close_ok(const uint8_t *p, size_t n) {
    if (!n)
        return true;
    unsigned code = p[0] * 256u + p[1];
    if (code < 1000 || code == 1004 || code == 1005 || code == 1006 ||
        (code > 1014 && code < 3000) || code >= 5000)
        return false;
    /* Validate the optional UTF-8 reason, including shortest form. */
    for (size_t i = 2; i < n;) {
        unsigned c = p[i++];
        if (c < 128)
            continue;
        if (c < 0xc2 || c > 0xf4)
            return false;
        unsigned extra = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
        if (n - i < extra)
            return false;
        uint32_t cp = c & (0x3f >> extra);
        for (unsigned j = 0; j < extra; j++) {
            if ((p[i] & 0xc0) != 0x80)
                return false;
            cp = (cp << 6) | (p[i++] & 63);
        }
        if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) ||
            (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff)
            return false;
    }
    return true;
}

static void apply_mask(uint8_t *p, size_t n, const uint8_t mask[4]) {
    for (size_t i = 0; i < n; i++)
        p[i] ^= mask[i % 4];
}

int n2t_ws_encode_frame(bool from_client, const uint8_t mask[4], const n2t_ws_frame *frame,
                        uint8_t *out, size_t cap, size_t *written) {
    if (!frame || !out || !written || (mask != NULL) != from_client ||
        (!frame->payload && frame->len))
        return -1;
    size_t n = frame->len;
    int rc = frame_ok(frame->opcode, frame->fin, n);
    if (rc)
        return rc;
    if (frame->opcode == N2T_WS_CLOSE && !close_ok(frame->payload, n))
        return -1;
    unsigned ext = n < 126 ? 0 : n <= 65535 ? 2 : 8;
    size_t header = 2 + ext + (mask ? 4 : 0);
    if (cap < header + n)
        return -1;
    out[0] = (frame->fin ? 128 : 0) | frame->opcode;
    out[1] = (mask ? 128 : 0) | (ext == 8 ? 127 : ext == 2 ? 126 : n);
    for (unsigned i = 0; i < ext; i++)
        out[2 + i] = (uint8_t)((uint64_t)n >> (8 * (ext - i - 1)));
    if (n)
        memcpy(out + header, frame->payload, n);
    if (mask) {
        memcpy(out + 2 + ext, mask, 4);
        apply_mask(out + header, n, mask);
    }
    *written = header + n;
    return 0;
}

int n2t_ws_decode_frame_limited(bool from_client, uint8_t *in, size_t len, size_t remaining,
                                n2t_ws_frame *frame, size_t *consumed) {
    if (!in || !frame || !consumed)
        return -1;
    if (len < 2)
        return N2T_WS_MORE;
    if ((in[0] & 0x70) || ((in[1] & 128) != 0) != from_client)
        return -1;
    uint8_t op = in[0] & 15;
    bool fin = (in[0] & 128) != 0;
    uint64_t n = in[1] & 127;
    int rc = frame_ok(op, fin, n);
    if (rc)
        return rc;
    unsigned ext = n == 127 ? 8 : n == 126 ? 2 : 0;
    if (ext) {
        if (len < 2 + ext)
            return N2T_WS_MORE;
        n = 0;
        for (unsigned i = 0; i < ext; i++)
            n = (n << 8) | in[2 + i];
        if (n < 126 || (ext == 8 && n <= 65535) || n > INT64_MAX)
            return N2T_WS_INVALID;
    }
    if (!(op & 8) && (n > N2T_WS_MAX_PAYLOAD || n > remaining))
        return N2T_WS_TOO_LARGE;
    size_t header = 2 + ext + (from_client ? 4 : 0);
    if (len < header + n)
        return N2T_WS_MORE;
    uint8_t *payload = in + header;
    if (from_client)
        apply_mask(payload, n, in + 2 + ext);
    if (op == N2T_WS_CLOSE && !close_ok(payload, n)) {
        if (from_client)
            apply_mask(payload, n, in + 2 + ext);
        return -1;
    }
    *frame = (n2t_ws_frame){fin, op, payload, (size_t)n};
    *consumed = header + (size_t)n;
    return 0;
}

int n2t_ws_decode_frame(bool from_client, uint8_t *in, size_t len, n2t_ws_frame *frame,
                        size_t *consumed) {
    return n2t_ws_decode_frame_limited(from_client, in, len, N2T_WS_MAX_PAYLOAD, frame, consumed);
}
