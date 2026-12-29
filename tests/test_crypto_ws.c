#include "../libn2t/n2t_crypto.h"
#include "../libn2t/n2t_ws.h"

#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr);                      \
            exit(EXIT_FAILURE);                                                                    \
        }                                                                                          \
    } while (0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static n2t_keypair alice, bob, other;
static const uint8_t psk[32] = {1, 2, 3};

typedef struct {
    n2t_crypto client, server;
    uint8_t request[N2T_CRYPTO_HELLO_SIZE], reply[N2T_CRYPTO_HELLO_SIZE];
} exchange;

static void start(exchange *x, const uint8_t *server_pin, const uint8_t *client_pin,
                  const uint8_t *client_psk, const uint8_t *server_psk) {
    CHECK(n2t_crypto_handshake_init(&x->client, N2T_CRYPTO_CLIENT, &alice, server_pin,
                                    client_psk) == 0);
    CHECK(n2t_crypto_handshake_init(&x->server, N2T_CRYPTO_SERVER, &bob, client_pin, server_psk) ==
          0);
    CHECK(n2t_crypto_client_hello(&x->client, x->request) == 0);
}

static int respond(exchange *x) {
    return n2t_crypto_server_hello(&x->server, x->request, sizeof x->request, x->reply);
}

static void destroy(exchange *x) {
    n2t_crypto_destroy(&x->client);
    n2t_crypto_destroy(&x->server);
    CHECK(sodium_is_zero((const uint8_t *)&x->client, sizeof x->client));
    CHECK(sodium_is_zero((const uint8_t *)&x->server, sizeof x->server));
}

static void connect_pair(exchange *x, const uint8_t *client_pin, const uint8_t *secret) {
    start(x, bob.pub, client_pin, secret, secret);
    CHECK(respond(x) == 0);
    CHECK(n2t_crypto_client_finish(&x->client, x->reply, sizeof x->reply) == 0);
    CHECK(!memcmp(x->client.peer, bob.pub, 32));
    CHECK(!memcmp(x->server.peer, alice.pub, 32));
    CHECK(memcmp(x->client.tx_key, x->client.rx_key, 32));
    CHECK(!memcmp(x->client.tx_key, x->server.rx_key, 32));
    CHECK(!memcmp(x->client.rx_key, x->server.tx_key, 32));
    CHECK(!x->client.tx_nonce && !x->client.rx_nonce);
    CHECK(!x->server.tx_nonce && !x->server.rx_nonce);
}

static void test_handshake(void) {
    exchange x;
    CHECK(n2t_crypto_keypair(&alice) == 0);
    CHECK(n2t_crypto_keypair(&bob) == 0);
    CHECK(n2t_crypto_keypair(&other) == 0);
    CHECK(memcmp(alice.pub, bob.pub, 32));
    CHECK(memcmp(alice.sec, bob.sec, 32));
    CHECK(n2t_crypto_handshake_init(&x.client, N2T_CRYPTO_CLIENT, &alice, NULL, psk) == -1);
    CHECK(n2t_crypto_handshake_init(&x.server, N2T_CRYPTO_SERVER, &bob, NULL, NULL) == -1);
    n2t_keypair broken = alice;
    broken.pub[0] ^= 1;
    CHECK(n2t_crypto_handshake_init(&x.client, N2T_CRYPTO_CLIENT, &broken, bob.pub, NULL) == -1);

    connect_pair(&x, NULL, psk);
    destroy(&x);
    const uint8_t zero[32] = {0};
    const uint8_t *bad[][4] = {
        {other.pub, alice.pub, NULL, NULL}, {bob.pub, other.pub, psk, psk},
        {bob.pub, alice.pub, psk, zero},    {bob.pub, alice.pub, NULL, zero},
        {bob.pub, alice.pub, zero, NULL},
    };
    for (size_t i = 0; i < COUNT(bad); i++) {
        start(&x, bad[i][0], bad[i][1], bad[i][2], bad[i][3]);
        CHECK(respond(&x) == -1);
        destroy(&x);
    }

    // Each failed authentication invalidates the receiver. Use fresh sessions.
    for (size_t i = 0; i < sizeof x.request; i++) {
        start(&x, bob.pub, alice.pub, psk, psk);
        x.request[i] ^= 1;
        CHECK(respond(&x) == -1);
        destroy(&x);

        start(&x, bob.pub, alice.pub, psk, psk);
        CHECK(respond(&x) == 0);
        x.reply[i] ^= 1;
        CHECK(n2t_crypto_client_finish(&x.client, x.reply, sizeof x.reply) == -1);
        destroy(&x);
    }
}

static uint8_t plain[N2T_CRYPTO_MAX_CHUNK + 1], opened[sizeof plain];
static uint8_t record[sizeof plain + N2T_CRYPTO_OVERHEAD];

static void round_trip(n2t_crypto *tx, n2t_crypto *rx, size_t len) {
    size_t n, got;
    uint64_t before = tx->tx_nonce;
    CHECK(rx->rx_nonce == before);
    CHECK(n2t_crypto_seal(tx, plain, len, record, len + N2T_CRYPTO_OVERHEAD, &n) == 0);
    CHECK(n == len + N2T_CRYPTO_OVERHEAD && tx->tx_nonce == before + 1);
    for (unsigned i = 0; i < 4; i++)
        CHECK(record[i] == (uint8_t)((n - 4) >> (8 * i)));
    memset(opened, 0, len);
    CHECK(n2t_crypto_open(rx, record, n, opened, len, &got) == 0);
    CHECK(got == len && !memcmp(opened, plain, len));
    CHECK(rx->rx_nonce == before + 1);
}

static void reject_record(n2t_crypto *rx, const uint8_t *data, size_t n) {
    uint64_t before = rx->rx_nonce;
    size_t got;
    CHECK(n2t_crypto_open(rx, data, n, opened, sizeof opened, &got) == -1);
    CHECK(rx->rx_nonce == before);
}

// Generate an otherwise authentic record even when seal would reject the input.
static void reference_record(n2t_crypto *rx, size_t len, bool use_aad) {
    uint8_t nonce[12] = {0};
    for (unsigned i = 0; i < 8; i++)
        nonce[4 + i] = (uint8_t)(rx->rx_nonce >> (8 * i));
    for (unsigned i = 0; i < 4; i++)
        record[i] = (uint8_t)((len + 16) >> (8 * i));
    CHECK(crypto_aead_chacha20poly1305_ietf_encrypt(record + 4, NULL, plain, len, record,
                                                    use_aad ? 4 : 0, NULL, nonce, rx->rx_key) == 0);
}

static void test_records(void) {
    exchange x;
    for (size_t i = 0; i < sizeof plain; i++)
        plain[i] = (uint8_t)(i + 1);
    for (int use_psk = 0; use_psk <= 1; use_psk++) {
        connect_pair(&x, alice.pub, use_psk ? psk : NULL);
        const size_t lengths[] = {0, 17, N2T_CRYPTO_MAX_CHUNK};
        for (size_t i = 0; i < COUNT(lengths); i++) {
            round_trip(&x.client, &x.server, lengths[i]);
            round_trip(&x.server, &x.client, lengths[i]);
        }
        destroy(&x);
    }

    connect_pair(&x, alice.pub, psk);
    n2t_crypto *tx = &x.client, *rx = &x.server;
    size_t n, got, next;
    CHECK(n2t_crypto_seal(tx, plain, sizeof plain, record, sizeof record, &n) == -1);
    CHECK(n2t_crypto_seal(tx, plain, 1, record, N2T_CRYPTO_OVERHEAD, &n) == -1);
    CHECK(tx->tx_nonce == 0);
    reference_record(rx, sizeof plain, true);
    reject_record(rx, record, sizeof record);
    reference_record(rx, 7, false);
    reject_record(rx, record, 7 + N2T_CRYPTO_OVERHEAD);

    uint8_t second[8 + N2T_CRYPTO_OVERHEAD];
    CHECK(n2t_crypto_seal(tx, plain, 7, record, sizeof record, &n) == 0);
    CHECK(n2t_crypto_seal(tx, plain, 8, second, sizeof second, &next) == 0);
    reject_record(rx, second, next);
    reject_record(rx, record, n - 1);
    CHECK(n2t_crypto_open(rx, record, n, opened, 6, &got) == -1);
    CHECK(rx->rx_nonce == 0);
    // Cover the length prefix, ciphertext and every byte of the tag.
    for (size_t i = 0; i < n; i++) {
        record[i] ^= 1;
        reject_record(rx, record, n);
        record[i] ^= 1;
    }
    CHECK(n2t_crypto_open(rx, record, n, opened, sizeof opened, &got) == 0);
    reject_record(rx, record, n);
    CHECK(n2t_crypto_open(rx, second, next, opened, sizeof opened, &got) == 0);
    CHECK(got == 8 && !memcmp(opened, plain, got));

    tx->tx_nonce = rx->rx_nonce = UINT64_MAX - 1;
    round_trip(tx, rx, 7);
    CHECK(n2t_crypto_seal(tx, plain, 7, record, sizeof record, &n) == -1);
    CHECK(tx->tx_nonce == UINT64_MAX);
    reference_record(rx, 7, true);
    reject_record(rx, record, 7 + N2T_CRYPTO_OVERHEAD);
    destroy(&x);
}

#define KEY "dGhlIHNhbXBsZSBub25jZQ=="
#define ACCEPT "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
#define REQUEST "GET /chat HTTP/1.1\r\nHost: server.example.com\r\n"
#define UPGRADE "Upgrade: websocket\r\nConnection: Upgrade\r\n"
#define VERSION "Sec-WebSocket-Version: 13\r\n"
#define CHALLENGE "Sec-WebSocket-Key: " KEY "\r\n"
#define STATUS "HTTP/1.1 101 Switching Protocols\r\n"
#define ANSWER "Sec-WebSocket-Accept: " ACCEPT "\r\n"
#define MIXED "uPgRaDe: WebSocket\r\ncONNECTION: keep-alive, UpGrAdE\r\n"

static void test_http(void) {
    const uint8_t nonce[] = "the sample nonce";
    char key[25], parsed[25], request[512], response[512];
    size_t n, m, used;
    CHECK(n2t_ws_build_client_request("x", "/chat#part", nonce, key, request,
                                      sizeof request, &n) == N2T_WS_INVALID);
    CHECK(!n2t_ws_build_client_request("x", "/chat%23part", nonce, key, request,
                                       sizeof request, &n));
    CHECK(!n2t_ws_parse_upgrade(request, n, parsed, &used) && used == n);
    CHECK(n2t_ws_build_client_request("server.example.com", "/chat", nonce, key, request,
                                      sizeof request, &n) == 0);
    CHECK(!strcmp(key, KEY) && n == strlen(request));
    CHECK(!strncmp(request, REQUEST, sizeof REQUEST - 1));
    CHECK(strstr(request, CHALLENGE));
    for (size_t i = 0; i < n; i++)
        CHECK(n2t_ws_parse_upgrade(request, i, parsed, &used) == N2T_WS_MORE);
    CHECK(n2t_ws_parse_upgrade(request, n, parsed, &used) == 0);
    CHECK(used == n && !strcmp(parsed, KEY));
    CHECK(n2t_ws_build_accept(parsed, response, sizeof response, &m) == 0);
    CHECK(!strcmp(response, STATUS UPGRADE ANSWER "\r\n") && m == strlen(response));
    for (size_t i = 0; i < m; i++)
        CHECK(n2t_ws_verify_server_accept(response, i, key, &used) == N2T_WS_MORE);
    CHECK(n2t_ws_verify_server_accept(response, m, key, &used) == 0 && used == m);
    const char zero_key[] = "AAAAAAAAAAAAAAAAAAAAAA==";
    CHECK(n2t_ws_verify_server_accept(response, m, zero_key, &used) == N2T_WS_INVALID);
    CHECK(n2t_ws_build_accept(key, response, m, &used) == -1);
    CHECK(n2t_ws_build_client_request("server.example.com", "/chat", nonce, key, request, n,
                                      &used) == -1);

    const char zero_reply[] = STATUS UPGRADE
        "Sec-WebSocket-Accept: ICX+Yqv66kxgM0FcWaLWlFLwTAI=\r\n\r\n";
    CHECK(n2t_ws_build_accept(zero_key, response, sizeof response, &m) == 0);
    CHECK(m == sizeof zero_reply - 1 && !strcmp(response, zero_reply));
    CHECK(n2t_ws_verify_server_accept(response, m, zero_key, &used) == 0 && used == m);

    const char mixed[] = REQUEST MIXED VERSION "SEC-websocket-Key:\t" KEY " \r\n\r\nxyz";
    const char reply[] = STATUS MIXED "sec-websocket-accept: " ACCEPT "\r\n\r\nxyz";
    CHECK(n2t_ws_parse_upgrade(mixed, sizeof mixed - 1, parsed, &used) == 0);
    CHECK(used == sizeof mixed - 4 && !strcmp(parsed, KEY));
    CHECK(n2t_ws_verify_server_accept(reply, sizeof reply - 1, KEY, &used) == 0);
    CHECK(used == sizeof reply - 4);

    char padded[N2T_WS_MAX_HTTP + 1];
    const char prefix[] = REQUEST UPGRADE VERSION CHALLENGE "X-Pad: ";
    memcpy(padded, prefix, sizeof prefix - 1);
    for (size_t len = N2T_WS_MAX_HTTP; len <= sizeof padded; len++) {
        memset(padded + strlen(prefix), 'a', len - strlen(prefix) - 4);
        memcpy(padded + len - 4, "\r\n\r\n", 4);
        int rc = n2t_ws_parse_upgrade(padded, len, parsed, &used);
        CHECK(len == N2T_WS_MAX_HTTP ? rc == 0 && used == len : rc == N2T_WS_INVALID);
    }

    const char *bad[] = {
        "GET /chat#part HTTP/1.1\r\nHost: x\r\n" UPGRADE VERSION CHALLENGE "\r\n",
        "POST / HTTP/1.1\r\nHost: x\r\n" UPGRADE VERSION CHALLENGE "\r\n",
        "GET / HTTP/1.1\r\n" UPGRADE VERSION CHALLENGE "\r\n",
        REQUEST UPGRADE VERSION "\r\n",
        REQUEST UPGRADE VERSION "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZR==\r\n\r\n",
        REQUEST UPGRADE VERSION CHALLENGE CHALLENGE "\r\n",
        REQUEST UPGRADE "Sec-WebSocket-Version: 12\r\n" CHALLENGE "\r\n",
        REQUEST "Upgrade: websocket\r\nConnection: upgraded\r\n" VERSION CHALLENGE "\r\n",
        REQUEST UPGRADE VERSION CHALLENGE "Bad Name: x\r\n\r\n",
        REQUEST UPGRADE VERSION CHALLENGE "NoColon\r\n\r\n",
        REQUEST UPGRADE VERSION CHALLENGE "Content-Length: 1\r\n\r\n",
        REQUEST UPGRADE VERSION CHALLENGE "X: x\n\r\n",
    };
    for (size_t i = 0; i < COUNT(bad); i++)
        CHECK(n2t_ws_parse_upgrade(bad[i], strlen(bad[i]), parsed, &used) == N2T_WS_INVALID);
    const char *bad_reply[] = {
        "HTTP/1.1 200 OK\r\n" UPGRADE ANSWER "\r\n",
        STATUS UPGRADE "Upgrade: websocket\r\n" ANSWER "\r\n",
        STATUS "Upgrade: websocket, h2c\r\nConnection: Upgrade\r\n" ANSWER "\r\n",
        STATUS UPGRADE ANSWER ANSWER "\r\n",
        STATUS UPGRADE "\r\n",
        STATUS UPGRADE ANSWER "Sec-WebSocket-Extensions: unknown\r\n\r\n",
    };
    for (size_t i = 0; i < COUNT(bad_reply); i++)
        CHECK(n2t_ws_verify_server_accept(bad_reply[i], strlen(bad_reply[i]), KEY, &used) ==
              N2T_WS_INVALID);
}

static uint8_t payload[N2T_WS_MAX_PAYLOAD + 1];
static uint8_t wire[sizeof payload + N2T_WS_MAX_HEADER];

static void frame_trip(bool client, bool fin, uint8_t op, uint8_t *data, size_t len) {
    const uint8_t mask[] = {0x37, 0xfa, 0x21, 0x3d};
    n2t_ws_frame src = {fin, op, data, len}, dst;
    size_t n, used;
    unsigned ext = len <= 125 ? 0 : len <= 65535 ? 2 : 8;
    size_t header = 2 + ext + (client ? 4 : 0);
    CHECK(n2t_ws_encode_frame(client, client ? NULL : mask, &src, wire, sizeof wire, &n) ==
          N2T_WS_INVALID);
    CHECK(n2t_ws_encode_frame(client, client ? mask : NULL, &src, wire, header + len - 1, &n) ==
          N2T_WS_INVALID);
    CHECK(n2t_ws_encode_frame(client, client ? mask : NULL, &src, wire, header + len, &n) == 0);
    CHECK(n == header + len && wire[0] == (op | (fin ? 128 : 0)));
    CHECK((wire[1] >> 7) == client);
    CHECK((wire[1] & 127) == (ext == 8 ? 127 : ext ? 126 : len));
    uint64_t value = 0;
    for (unsigned i = 0; i < ext; i++)
        value = value * 256 + wire[2 + i];
    CHECK(!ext || value == len);
    if (client)
        CHECK(!memcmp(wire + 2 + ext, mask, 4));
    for (size_t i = 0; i < len; i++)
        CHECK(wire[header + i] == (data[i] ^ (client ? mask[i % 4] : 0)));
    CHECK(n2t_ws_decode_frame(!client, wire, n, &dst, &used) == N2T_WS_INVALID);
    for (size_t i = 0; i < header; i++)
        CHECK(n2t_ws_decode_frame(client, wire, i, &dst, &used) == N2T_WS_MORE);
    if (len && !(op & 8)) {
        CHECK(n2t_ws_decode_frame_limited(client, wire, 1 + ext, len - 1, &dst, &used) ==
              N2T_WS_MORE);
        CHECK(n2t_ws_decode_frame_limited(client, wire, 2 + ext, len - 1, &dst, &used) ==
              N2T_WS_TOO_LARGE);
    }
    CHECK(n2t_ws_decode_frame(client, wire, n - 1, &dst, &used) == N2T_WS_MORE);
    wire[n] = 0xab;
    size_t budget = op & 8 ? 0 : len;
    CHECK(n2t_ws_decode_frame_limited(client, wire, n + 1, budget, &dst, &used) == 0);
    CHECK(used == n && wire[n] == 0xab && dst.fin == fin && dst.opcode == op);
    CHECK(dst.len == len && dst.payload == wire + header && !memcmp(dst.payload, data, len));
}

static void test_frames(void) {
    const size_t lengths[] = {0, 125, 126, 65535, 65536, N2T_WS_MAX_PAYLOAD};
    for (size_t i = 0; i < sizeof payload; i++)
        payload[i] = (uint8_t)(i * 13);
    uint8_t close_data[] = {3, 232, 'a', 0xe2, 0x82, 0xac};
    for (int client = 0; client <= 1; client++) {
        for (size_t i = 0; i < COUNT(lengths); i++)
            frame_trip(client, true, N2T_WS_BINARY, payload, lengths[i]);
        frame_trip(client, false, N2T_WS_BINARY, payload, 3);
        frame_trip(client, true, N2T_WS_PING, payload, 125);
        frame_trip(client, true, N2T_WS_PONG, payload, 125);
        frame_trip(client, true, N2T_WS_CONTINUATION, payload, 7);
        frame_trip(client, true, N2T_WS_CLOSE, close_data, 0);
        frame_trip(client, true, N2T_WS_CLOSE, close_data, sizeof close_data);
    }

    size_t used;
    n2t_ws_frame dst;
    uint8_t invalid[][10] = {
        {0xc2, 0},           {0xa2, 0},
        {0x92, 0},           {0x83, 0},
        {0x82, 126, 0, 125}, {0x82, 127, 0, 0, 0, 0, 0, 0, 255, 255},
        {0x82, 127, 128},
    };
    for (size_t i = 0; i < COUNT(invalid); i++)
        CHECK(n2t_ws_decode_frame(false, invalid[i], sizeof invalid[i], &dst, &used) ==
              N2T_WS_INVALID);
    uint8_t oversized[] = {0x82, 127, 0, 0, 0, 0, 1, 0, 0, 13}; // 16 MiB + 13
    CHECK(n2t_ws_decode_frame(false, oversized, sizeof oversized - 1, &dst, &used) == N2T_WS_MORE);
    CHECK(n2t_ws_decode_frame(false, oversized, sizeof oversized, &dst, &used) == N2T_WS_TOO_LARGE);
    oversized[0] = 0x80; // Continuation
    CHECK(n2t_ws_decode_frame_limited(false, oversized, sizeof oversized, SIZE_MAX, &dst, &used) ==
          N2T_WS_TOO_LARGE);
    n2t_ws_frame large = {true, N2T_WS_BINARY, payload, sizeof payload};
    CHECK(n2t_ws_encode_frame(false, NULL, &large, wire, sizeof wire, &used) == N2T_WS_INVALID);

    // Handcraft wire input independently so both codec paths see each invalid case.
    uint8_t bad[][8] = {
        {0x81, 0},
        {0x81, 126},
        {0x09, 0},
        {0x0a, 0},
        {0x08, 0},
        {0x89, 126},
        {0x8a, 126},
        {0x88, 126},
        {0x88, 1, 3},
        {0x88, 2, 3, 237},
        {0x88, 4, 3, 232, 0xc0, 0x80},
        {0x88, 4, 3, 232, 0xe2, 0x82},
        {0x88, 5, 3, 232, 0xed, 0xa0, 0x80},
        {0x88, 6, 3, 232, 0xf4, 0x90, 0x80, 0x80},
    };
    for (size_t i = 0; i < COUNT(bad); i++) {
        uint8_t *p = bad[i];
        int expected = p[0] == 0x81 ? N2T_WS_UNSUPPORTED : N2T_WS_INVALID;
        n2t_ws_frame src = {!!(p[0] & 128), p[0] & 15, p[1] == 126 ? payload : p + 2, p[1]};
        CHECK(n2t_ws_encode_frame(false, NULL, &src, wire, sizeof wire, &used) == expected);
        CHECK(n2t_ws_decode_frame(false, p, p[1] == 126 ? 2 : 2 + p[1], &dst, &used) == expected);
    }
}

int main(void) {
    test_handshake();
    test_records();
    test_http();
    test_frames();
    puts("crypto and WebSocket tests passed");
    return 0;
}
