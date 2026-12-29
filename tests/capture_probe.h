#pragma once
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "n2t_client.h"
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static void probe_fd(const char *name, int fd) {
    char value[32];
    snprintf(value, sizeof value, "%d", fd);
    assert(!setenv(name, value, 1));
}

static void probe(int fd, const char *path) {
    probe_fd("N2T_TEST_COUNTER", fd);
    assert(!setenv("LD_PRELOAD", path, 1));
}

static off_t captures(int fd) {
    off_t n = lseek(fd, 0, SEEK_CUR);
    assert(n >= 0);
    return n;
}

static int64_t milliseconds(void) {
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static n2t_client *viewer;
static uint32_t id;
static void connect_viewer(const char *path) {
    id = 0;
    viewer = NULL;
    for (int i = 0; i < 500 && !viewer; i++) {
        usleep(10000);
        viewer = n2t_client_connect_unix(path);
    }
    assert(viewer);
}

static n2t_bytes next_message(uint16_t op, bool strict_frame) {
    for (;;) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_step(viewer, 5000) == 1);
        assert(n2t_client_poll_frame(viewer, &h, &p, &len, &fd) == 1 && fd < 0);
        assert(h.opcode != N2T_OP_ERROR);
        if (strict_frame && (h.opcode == N2T_OP_RASTER_TILE || h.opcode == N2T_OP_FRAME_COMMIT))
            assert(h.opcode == op && id && h.target_id == id);
        if (h.opcode == N2T_OP_SURFACE_CONFIGURE) {
            assert(h.target_id && (!id || id == h.target_id));
            id = h.target_id;
        }
        if (h.opcode == N2T_OP_FRAME_COMMIT) {
            n2t_frame_commit m;
            assert(n2t_decode_frame_commit(&m, p, len) == (int)len);
            assert(!n2t_client_frame_ack(viewer, h.target_id, m.sequence, 4));
        }
        if (h.opcode == op) return (n2t_bytes){p, len};
    }
}

static n2t_bytes next(uint16_t op) {
    return next_message(op, false);
}

static void title(const char *expected) {
    n2t_surface_title t;
    do {
        n2t_bytes b = next(N2T_OP_SURFACE_TITLE);
        assert(n2t_decode_surface_title(&t, b.data, b.len) > 0);
    } while (!t.title.len);
    assert(t.title.len == strlen(expected) && !memcmp(t.title.data, expected, t.title.len));
}

static n2t_raster_tile next_tile(void) {
    n2t_bytes b = next_message(N2T_OP_RASTER_TILE, true);
    n2t_raster_tile tile;
    assert(n2t_decode_raster_tile(&tile, b.data, b.len) == (int)b.len);
    assert(tile.w && tile.h && tile.format == N2T_PIXEL_FORMAT_RGBA8 && tile.stride == 4ull * tile.w);
    assert(tile.pixels.len == (uint64_t)tile.stride * tile.h);
    return tile;
}
