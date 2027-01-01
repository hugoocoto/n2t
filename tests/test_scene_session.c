#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_pixels.h"
#include "n2t_server.h"
#include "n2t_session.h"
#define n2t_shm_attach unused_shm_attach
#include "n2t_shm.h"
#undef n2t_shm_attach

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sys/resource.h>
#ifdef __GLIBC_PREREQ
#if __GLIBC_PREREQ(2, 33)
#include <malloc.h>
#define HAVE_MALLINFO2 1
#endif
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n2t_fd_internal.h"
#include <unistd.h>

#define CHECK(expr) do {                                                 \
    if (!(expr)) {                                                       \
        fprintf(stderr, "%s:%d: %s: %s failed\n", __FILE__, __LINE__,    \
                __func__, #expr);                                        \
        exit(EXIT_FAILURE);                                              \
    }                                                                    \
} while (0)

static const n2t_surface_create small = {.width = 3, .height = 2, .scale = 1};
static const uint8_t draw[] = {
    20, 0, 0, 0,
    N2T_DRAW_CLEAR, 0, 4, 0, 0, 0, 1, 2, 3, 4,
    N2T_DRAW_CLEAR, 0, 4, 0, 0, 0, 5, 6, 7, 8
};
static const uint8_t pixels[] = {
    1, 2, 3, 4,  7, 6, 5, 8,  9, 10, 11, 255,
    12, 13, 14, 15,  18, 17, 16, 19,  20, 21, 22, 255
};

static void stage_frame(n2t_surface *s)
{
    uint8_t command[10];
    for (unsigned i = 0; i < 2; ++i) {
        n2t_draw_clear clear = {.color = i ? 0x08070605 : 0x04030201};
        CHECK(n2t_encode_draw_clear(command, sizeof command, &clear) == 10);
        CHECK(n2t_scene_draw_list(s, &(n2t_draw_list){{command, sizeof command}}) == 0);
    }
    memset(command, 0, sizeof command);
    uint8_t columns[][10] = {
        {1, 2, 3, 4, 99, 12, 13, 14, 15, 99},
        {5, 6, 7, 8, 99, 16, 17, 18, 19, 99},
        {9, 10, 11, 99, 99, 20, 21, 22, 99, 99}
    };
    const uint16_t formats[] = {N2T_PIXEL_FORMAT_RGBA8, N2T_PIXEL_FORMAT_BGRA8,
                                N2T_PIXEL_FORMAT_RGB8};
    for (int x = 0; x < 3; ++x) {
        n2t_raster_tile t = {.x = x, .w = 1, .h = 2, .format = formats[x],
                             .stride = 5, .pixels = {columns[x], sizeof columns[x]}};
        CHECK(n2t_scene_raster_tile(s, &t) == 0);
        memset(columns[x], 0, sizeof columns[x]);
    }
}

static void check_frame(const n2t_surface *s, uint64_t seq)
{
    CHECK(s && s->committed_seq == seq);
    CHECK(s->committed.draw_len == sizeof draw && s->committed.draw_payload);
    CHECK(memcmp(s->committed.draw_payload, draw, sizeof draw) == 0);
    CHECK(s->committed.rgba && memcmp(s->committed.rgba, pixels, sizeof pixels) == 0);
}

static n2t_attachment *attach(n2t_session *s, uint32_t client, uint32_t id, uint8_t role)
{
    CHECK(n2t_session_attach_client(s, client, role, false) == 0);
    CHECK(n2t_session_attach_surface(s, client, id) == 0);
    n2t_attachment *a = n2t_session_attachment(s, client, id);
    CHECK(a && a->role == role && a->read_only == (role == N2T_CLIENT_ROLE_SPECTATOR));
    return a;
}

static void check_list(n2t_session_store *store, n2t_session *s, n2t_session *other,
                       unsigned clients)
{
    n2t_session_info list[2] = {0};
    CHECK(n2t_session_store_list(store, NULL, 0) == 2);
    CHECK(n2t_session_store_list(store, list, 1) == 2);
    CHECK(list[0].session_id && !list[1].session_id);
    CHECK(n2t_session_store_list(store, list, 2) == 2);
    CHECK(list[0].session_id != list[1].session_id);
    for (unsigned i = 0; i < 2; ++i) {
        n2t_session *expected = list[i].session_id == s->session_id ? s : other;
        CHECK(list[i].session_id == expected->session_id);
        CHECK(list[i].clients == (expected == s ? clients : 0));
        CHECK(list[i].name.len == strlen(expected->name));
        CHECK(memcmp(list[i].name.data, expected->name, list[i].name.len) == 0);
    }
}

static void test_persistence(void)
{
    const char *path = "/home/hugo/code/n2t", *suffix = "/home/hugo/code/n2t#2";
    n2t_session_store store = {0};
    n2t_session *s, *other, *duplicate;
    CHECK(n2t_session_store_create(&store, path, &s) == 0);
    CHECK(n2t_session_store_create(&store, suffix, &other) == 0);
    CHECK(n2t_session_store_create(&store, path, &duplicate) == -EEXIST);
    uint32_t sid = s->session_id;
    CHECK(sid && other->session_id && sid != other->session_id);
    CHECK(n2t_session_find_by_name(&store, suffix) == other);
    CHECK(n2t_session_find_by_id(&store, other->session_id) == other);

    n2t_surface *root, *child;
    CHECK(n2t_session_add_surface(s, 42, &small, &root) == 0);
    CHECK(n2t_session_add_surface(s, 42, &small, &child) == 0);
    uint32_t id = root->surface_id, cid = child->surface_id;
    CHECK(id && cid && id != cid && s->root_surface_id == id);
    CHECK(!n2t_session_find_surface(other, id));
    CHECK(n2t_scene_embed(root, child, &(n2t_compose_embed){cid, 1, 0, 2, 2, 0}) == 0);
    CHECK(n2t_session_attach_surface(s, 1, id) == -ENOENT);
    attach(s, 1, id, N2T_CLIENT_ROLE_VIEWER);
    attach(s, 2, id, N2T_CLIENT_ROLE_VIEWER);
    CHECK(n2t_session_attach_surface(s, 1, cid) == 0);
    CHECK(n2t_session_attach_surface(s, 1, cid) == -EEXIST);
    check_list(&store, s, other, 2);
    stage_frame(root);
    CHECK(n2t_scene_commit(root, 7) == 0);
    stage_frame(child);
    CHECK(n2t_scene_commit(child, 8) == 0);

    n2t_share_policy policy = {.resize_policy = N2T_RESIZE_POLICY_FIXED_SCALED};
    CHECK(!n2t_session_set_policy(s, &policy, 1280, 720));
    n2t_resize_event v;
    CHECK(!n2t_session_effective_viewport(s, cid, 1, &v));
    CHECK(v.width == small.width && v.height == small.height && v.scale == small.scale);
    CHECK(n2t_session_detach_client(s, 1, 0) == 0);
    CHECK(!n2t_session_attachment(s, 1, cid));
    CHECK(!n2t_session_effective_viewport(s, cid, 0, &v));
    CHECK(v.width == small.width && v.height == small.height && v.scale == small.scale);

    CHECK(n2t_session_detach_client(s, 2, 0) == 0);
    CHECK(n2t_session_find_by_name(&store, path) == s);
    CHECK(n2t_session_find_by_id(&store, sid) == s);
    CHECK(!s->attachments && s->root_surface_id == id);
    check_list(&store, s, other, 1);
    uint32_t ids[2];
    CHECK(n2t_session_surface_ids(s, ids, 2) == 2);
    CHECK((ids[0] == id && ids[1] == cid) || (ids[1] == id && ids[0] == cid));
    check_frame(n2t_session_find_surface(s, id), 7);
    n2t_attachment *viewer = attach(s, 3, id, N2T_CLIENT_ROLE_VIEWER);
    n2t_surface *visible[2];
    CHECK(n2t_scene_collect_visible(n2t_session_find_surface(s, viewer->surface_id),
                                    visible, 2) == 2);
    CHECK(visible[0] == root && visible[1] == child);
    check_frame(visible[0], 7);
    check_frame(visible[1], 8);
    CHECK(n2t_session_remove_surface(s, id) == 0);
    CHECK(!n2t_session_attachment(s, 3, id) && n2t_session_attachment(s, 3, 0));
    CHECK(!child->parent && s->root_surface_id == cid);
    CHECK(n2t_session_destroy(&store, sid) == 0);
    CHECK(!n2t_session_find_by_name(&store, path) && !n2t_session_find_by_id(&store, sid));
    CHECK(n2t_session_store_list(&store, NULL, 0) == 1);
    n2t_session_store_destroy(&store);
    CHECK(!store.sessions);
}

static void test_atomic_frame(void)
{
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    stage_frame(&s);
    CHECK(!s.committed.draw_payload && !s.committed.rgba && !s.committed_seq);
    CHECK(n2t_scene_commit(&s, 0) == -EINVAL);
    CHECK(!s.committed.draw_payload && !s.committed.rgba && !s.committed_seq);
    CHECK(n2t_scene_commit(&s, 5) == 0);
    check_frame(&s, 5);
    CHECK(!s.raster_base_seq && s.committed.raster_damage.w == 3 &&
          s.committed.raster_damage.h == 2);
    CHECK(!s.pending.draw_payload && !s.pending.rgba);

    uint8_t data[8] = {90, 91, 92, 93};
    const uint16_t fmt = N2T_PIXEL_FORMAT_RGBA8;
    const n2t_raster_tile invalid[] = {
        {-1, 0, 1, 1, fmt, 4, {data, 4}},
        {2, 0, 2, 1, fmt, 8, {data, 8}},
        {0, 1, 1, 2, fmt, 4, {data, 8}},
        {1, 0, UINT32_MAX, 1, fmt, 4, {data, 4}},
        {0, 0, 1, 2, fmt, 0x80000004u, {data, 8}},
        {0, 0, 1, 1, fmt, 3, {data, 3}},
        {0, 0, 1, 1, fmt, 4, {data, 3}},
        {0, 0, 1, 1, UINT16_MAX, 4, {data, 4}},
        {0, 0, 1, 1, fmt, 4, {NULL, 4}}
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        CHECK(n2t_scene_raster_tile(&s, &invalid[i]) == -EINVAL);
        CHECK(!s.pending.rgba);
        check_frame(&s, 5);
    }
    n2t_raster_tile patch = {1, 1, 1, 1, fmt, 4, {data, 4}};
    CHECK(n2t_scene_raster_tile(&s, &patch) == 0);
    CHECK(n2t_scene_draw_list(&s, &(n2t_draw_list){0}) == 0);
    check_frame(&s, 5);
    n2t_scene_discard(&s);
    check_frame(&s, 5);
    CHECK(!s.pending.raster_damage.w && s.committed.raster_damage.w == 3);
    CHECK(!s.pending.regions.count);
    CHECK(n2t_scene_raster_tile(&s, &patch) == 0);
    CHECK(n2t_scene_commit(&s, 9) == 0);
    n2t_scene_rect r = s.committed.raster_damage;
    CHECK(s.raster_base_seq == 5 && r.x == 1 && r.y == 1 && r.w == 1 && r.h == 1);
    uint8_t expected[sizeof pixels];
    memcpy(expected, pixels, sizeof pixels);
    memcpy(expected + 16, data, 4);
    CHECK(memcmp(s.committed.rgba, expected, sizeof expected) == 0);
    CHECK(s.committed.draw_len == sizeof draw && !memcmp(s.committed.draw_payload, draw, sizeof draw));
    CHECK(n2t_scene_draw_list(&s, &(n2t_draw_list){0}) == 0);
    CHECK(n2t_scene_commit(&s, 10) == 0);
    CHECK(!s.raster_base_seq && !s.committed.raster_damage.w);
    CHECK(s.committed.draw_len == 4 && !memcmp(s.committed.draw_payload, "\0\0\0\0", 4));
    CHECK(memcmp(s.committed.rgba, expected, sizeof expected) == 0);
    n2t_scene_destroy(&s);
}

static void test_shared_pixels(void)
{
    CHECK(!n2t_pixels_alloc(SIZE_MAX));
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_commit(&s, 1) == 0);
    uint8_t *first = n2t_pixels_retain(s.committed.rgba);
    uint8_t *second = n2t_pixels_retain(s.committed.rgba);
    CHECK(first == second && first == s.committed.rgba);
    uint8_t patch[] = {90, 91, 92, 93};
    n2t_raster_tile tile = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {patch, 4}};
    CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
    CHECK(n2t_scene_commit(&s, 2) == 0);
    CHECK(s.committed.rgba != first && !memcmp(s.committed.rgba, patch, 4));
    n2t_pixels_release(first);
    n2t_scene_destroy(&s);
    CHECK(!memcmp(second, pixels, sizeof pixels));
    n2t_pixels_release(second);
}

static unsigned fd_count(void)
{
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        unsigned count = 0;
        errno = 0;
        for (struct dirent *entry; (entry = readdir(dir));)
            if (entry->d_name[0] != '.')
                ++count;
        CHECK(errno == 0);
        CHECK(closedir(dir) == 0);
        return count;
    }
    struct rlimit lim;
    int max = getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur < 4096
              ? (int)lim.rlim_cur : 4096;
    unsigned count = 0;
    for (int fd = 0; fd < max; ++fd)
        if (fcntl(fd, F_GETFD) >= 0 || errno != EBADF)
            ++count;
    return count;
}

static int make_buffer(void)
{
    /* Four-byte prefix, then two rows padded to 16 bytes. */
    const uint8_t bytes[36] = {
        [8] = 51, 52, 53, 54, [24] = 61, 62, 63, 64
    };
    int fd = n2t_tmpfd("scene-test");
    CHECK(fd >= 0);
    CHECK(write(fd, bytes, sizeof bytes) == (ssize_t)sizeof bytes);
    return fd;
}

static void test_shm(void)
{
    unsigned before = fd_count();
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_commit(&s, 1) == 0);
    n2t_shm_attach info = {.buffer_id = 17, .offset = 4, .size = 32, .width = 3,
                           .height = 2, .stride = 16, .format = N2T_PIXEL_FORMAT_RGBA8};
    n2t_shm producer;
    CHECK(n2t_shm_create(info.offset + info.size, &producer) == 0);
    int fd = make_buffer(), replacement = dup(producer.fd);
    CHECK(replacement >= 0);
    n2t_shm_attach bad = info;
    bad.stride = 11;
    CHECK(n2t_scene_shm_attach(&s, &bad, fd) == -EINVAL);
    bad = info;
    bad.size = 31;
    CHECK(n2t_scene_shm_attach(&s, &bad, fd) == -EINVAL);
    bad = info;
    bad.offset = 5;
    CHECK(n2t_scene_shm_attach(&s, &bad, fd) == -EINVAL);
    bad = info;
    bad.format = UINT16_MAX;
    CHECK(n2t_scene_shm_attach(&s, &bad, fd) == -EINVAL);
    CHECK(!s.buffers);
    CHECK(n2t_scene_shm_attach(&s, &info, fd) == 0);
    CHECK(n2t_scene_shm_attach(&s, &info, replacement) == -EEXIST);
    CHECK(fcntl(replacement, F_GETFD) >= 0);
    n2t_shm_damage damage = {.buffer_id = 17, .x = 1, .w = 1, .h = 2, .sequence = 3};
    n2t_shm_release release = {0};
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(ftruncate(fd, 0) == 0); /* Damage must already be copied. */
    CHECK(n2t_scene_commit(&s, 2) == -EINVAL);
    check_frame(&s, 1);
    CHECK(s.committed.raster_damage.w == 3 && s.pending.raster_damage.w == 1);
    CHECK(!n2t_scene_take_release(&s, &release));
    CHECK(n2t_scene_commit(&s, 3) == 0);
    n2t_scene_rect r = s.committed.raster_damage;
    CHECK(s.raster_base_seq == 1 && r.x == 1 && r.y == 0 && r.w == 1 && r.h == 2);
    CHECK(s.committed.regions.count == 1 && !s.pending.regions.count);
    uint8_t expected[sizeof pixels];
    memcpy(expected, pixels, sizeof pixels);
    memcpy(expected + 4, (uint8_t[]){51, 52, 53, 54}, 4);
    memcpy(expected + 16, (uint8_t[]){61, 62, 63, 64}, 4);
    CHECK(s.committed_seq == 3 && !memcmp(s.committed.rgba, expected, sizeof expected));
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EINVAL);
    damage.sequence = 4;
    CHECK(n2t_scene_shm_damage(&s, &damage) == -ENOENT);
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 17);
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    CHECK(!n2t_scene_take_release(&s, &release));
    CHECK(fd_count() == before + 2);

    CHECK(n2t_scene_shm_attach(&s, &info, replacement) == 0);
    for (damage.sequence = 2; damage.sequence <= 3; ++damage.sequence) {
        CHECK(n2t_scene_shm_damage(&s, &damage) == -EINVAL);
        CHECK(!s.pending.rgba && !s.has_pending_damage && !s.buffers->in_use);
    }
    memset(producer.data, 0x7f, producer.size);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(s.pending.rgba[4] == 0x7f && s.pending.rgba[16] == 0x7f);
    n2t_scene_discard(&s);
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 17);
    CHECK(fcntl(replacement, F_GETFD) == -1 && errno == EBADF);
    CHECK(!n2t_scene_take_release(&s, &release));
    CHECK(fd_count() == before + 1);

    int pending = dup(producer.fd), idle = make_buffer();
    CHECK(n2t_scene_shm_attach(&s, &info, pending) == 0);
    memset(producer.data, 0x42, producer.size);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(s.pending.rgba[4] == 0x42 && s.pending.rgba[16] == 0x42);
    n2t_shm_destroy(&producer);
    info.buffer_id = 18;
    CHECK(n2t_scene_shm_attach(&s, &info, idle) == 0);
    n2t_scene_destroy(&s);
    CHECK(fcntl(pending, F_GETFD) == -1 && errno == EBADF);
    CHECK(fcntl(idle, F_GETFD) == -1 && errno == EBADF);
    CHECK(fd_count() == before);
}

static void test_damage_lifetime(void)
{
    unsigned before = fd_count();
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    n2t_shm_attach info = {.buffer_id = 1, .offset = 4, .size = 32, .width = 3,
                           .height = 2, .stride = 16, .format = N2T_PIXEL_FORMAT_RGBA8};
    n2t_shm_damage d = {.buffer_id = 1, .x = 1, .w = 1, .h = 2};
    n2t_shm_release release;
    int fd = make_buffer();
    CHECK(n2t_scene_shm_attach(&s, &info, fd) == 0);
    CHECK(n2t_scene_shm_damage(&s, &d) == -EINVAL);
    CHECK(ftruncate(fd, 26) == 0); /* Partial second row. */
    d.sequence = 1;
    CHECK(n2t_scene_shm_damage(&s, &d) == -EIO);
    CHECK(!s.pending.rgba && !s.has_pending_damage && !s.buffers->in_use);
    CHECK(!s.pending.raster_damage.w);
    CHECK(ftruncate(fd, 36) == 0);
    info.buffer_id = 2;
    CHECK(n2t_scene_shm_attach(&s, &info, make_buffer()) == 0);
    CHECK(n2t_scene_shm_damage(&s, &d) == 0);
    d.sequence = 2;
    d.buffer_id = 2;
    CHECK(n2t_scene_shm_damage(&s, &d) == -EINVAL);
    CHECK(!s.buffers->in_use);
    d.sequence = 1;
    uint8_t *raster = s.pending.rgba;
#ifdef HAVE_MALLINFO2
    size_t allocated = mallinfo2().uordblks;
#endif
    for (unsigned i = 0; i < 8192; ++i) {
        d.buffer_id = 1 + i % 2;
        CHECK(n2t_scene_shm_damage(&s, &d) == 0);
        CHECK(s.pending.rgba == raster && s.has_pending_damage && s.pending_damage_seq == 1);
    }
#ifdef HAVE_MALLINFO2
    CHECK(mallinfo2().uordblks <= allocated + 4096);
#endif
    CHECK(s.buffers->in_use && s.buffers->next->in_use);
    uint8_t patch[4] = {8, 9, 10, 11};
    n2t_raster_tile t = {2, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {patch, sizeof patch}};
    CHECK(n2t_scene_raster_tile(&s, &t) == 0);
    CHECK(n2t_scene_commit(&s, 0) == -EINVAL);
    CHECK(!n2t_scene_take_release(&s, &release));
    CHECK(n2t_scene_commit(&s, 1) == 0);
    CHECK(!s.has_pending_damage && !s.pending_damage_seq && s.committed.rgba[16] == 61);
    n2t_scene_rect r = s.committed.raster_damage;
    CHECK(r.x == 1 && r.y == 0 && r.w == 2 && r.h == 2);
    CHECK(n2t_scene_take_release(&s, &release));
    uint32_t first = release.buffer_id;
    CHECK(n2t_scene_take_release(&s, &release));
    CHECK((first == 1 && release.buffer_id == 2) || (first == 2 && release.buffer_id == 1));
    CHECK(!n2t_scene_take_release(&s, &release) && !s.buffers);
    CHECK(fd_count() == before);

    CHECK(n2t_scene_shm_attach(&s, &info, make_buffer()) == 0);
    d.buffer_id = info.buffer_id;
    d.sequence = 2;
    CHECK(n2t_scene_shm_damage(&s, &d) == 0);
    n2t_surface_configure resize = {.width = 4, .height = 3, .scale = 1};
    CHECK(n2t_scene_configure(&s, &resize) == 0);
    CHECK(!s.has_pending_damage && !s.pending.rgba && !s.committed.rgba);
    CHECK(!s.pending.raster_damage.w && !s.committed.raster_damage.w && !s.raster_base_seq);
    CHECK(!s.pending.regions.count && !s.committed.regions.count);
    CHECK(s.committed_seq == 1 && s.width == 4 && s.height == 3);
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 2);
    CHECK(!n2t_scene_take_release(&s, &release));
    CHECK(n2t_scene_commit(&s, 3) == 0);
    n2t_scene_destroy(&s);
    CHECK(fd_count() == before);
}

static void test_contiguous_damage(void)
{
    unsigned before = fd_count();
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    n2t_shm_attach info = {.buffer_id = 1, .offset = 4, .size = 24, .width = 3,
                           .height = 2, .stride = 12, .format = N2T_PIXEL_FORMAT_RGBA8};
    n2t_shm_damage damage = {.buffer_id = 1, .w = 3, .h = 2, .sequence = 1};
    int fd = make_buffer();
    CHECK(n2t_scene_shm_attach(&s, &info, fd) == 0);
    CHECK(ftruncate(fd, 26) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EIO);
    CHECK(!s.pending.rgba && !s.has_pending_damage && !s.buffers->in_use);

    uint8_t pixels[24];
    for (size_t i = 0; i < sizeof pixels; ++i)
        pixels[i] = (uint8_t)(i + 1);
    CHECK(pwrite(fd, pixels, sizeof pixels, info.offset) == (ssize_t)sizeof pixels);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(n2t_scene_commit(&s, 1) == 0);
    CHECK(!memcmp(s.committed.rgba, pixels, sizeof pixels));
    n2t_shm_release release;
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 1);
    n2t_scene_destroy(&s);
    CHECK(fd_count() == before);
}

static void test_padded_replacement(void)
{
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_commit(&s, 1) == 0);
    uint8_t *old = n2t_pixels_retain(s.committed.rgba);
    int fd = make_buffer();
    n2t_shm_attach info = {.buffer_id = 1, .offset = 4, .size = 32, .width = 3,
                           .height = 2, .stride = 16, .format = N2T_PIXEL_FORMAT_BGRA8};
    n2t_shm_damage damage = {.buffer_id = 1, .w = 3, .h = 2, .sequence = 2};
    CHECK(n2t_scene_shm_attach(&s, &info, fd) == 0);
    CHECK(ftruncate(fd, 28) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EIO);
    CHECK(!s.pending.rgba && !s.pending.regions.count && !s.has_pending_damage);
    check_frame(&s, 1);
    CHECK(ftruncate(fd, 36) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(ftruncate(fd, 0) == 0);
    /* A failed second submission must preserve the staged replacement. */
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EIO);
    CHECK(n2t_scene_commit(&s, 2) == 0);
    const uint8_t expected[24] = {[4] = 53, 52, 51, 54, [16] = 63, 62, 61, 64};
    CHECK(!memcmp(s.committed.rgba, expected, sizeof expected));
    CHECK(s.raster_base_seq == 1 && s.committed.regions.count == 1);
    CHECK(s.committed.raster_damage.w == 3 && s.committed.raster_damage.h == 2);
    n2t_shm_release release;
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 1);
    n2t_scene_destroy(&s);
    CHECK(!memcmp(old, pixels, sizeof pixels));
    n2t_pixels_release(old);
}

static void test_row_replacement(void)
{
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_commit(&s, 1) == 0);
    uint8_t *old = n2t_pixels_retain(s.committed.rgba);
    int fd = make_buffer();
    n2t_shm_attach info = {.buffer_id = 1, .offset = 4, .size = 32, .width = 3,
                           .height = 2, .stride = 16, .format = N2T_PIXEL_FORMAT_BGRA8};
    n2t_shm_damage damage = {.buffer_id = 1, .y = 1, .w = 3, .h = 1, .sequence = 2};
    CHECK(n2t_scene_shm_attach(&s, &info, fd) == 0);
    CHECK(ftruncate(fd, 28) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EIO);
    CHECK(!s.pending.rgba && !s.has_pending_damage);
    CHECK(ftruncate(fd, 36) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    check_frame(&s, 1);
    CHECK(n2t_scene_commit(&s, 2) == 0);
    const uint8_t bottom[12] = {[4] = 63, 62, 61, 64};
    CHECK(!memcmp(s.committed.rgba, pixels, 12));
    CHECK(!memcmp(s.committed.rgba + 12, bottom, 12));
    CHECK(s.committed.raster_damage.y == 1 && s.committed.raster_damage.h == 1);
    n2t_shm_release release;
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 1);

    uint8_t top[12] = {77};
    n2t_raster_tile tile = {0, 0, 3, 1, N2T_PIXEL_FORMAT_RGBA8, 12, {top, 12}};
    CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
    CHECK(n2t_scene_commit(&s, 3) == 0);
    CHECK(!memcmp(s.committed.rgba, top, 12));
    CHECK(!memcmp(s.committed.rgba + 12, bottom, 12));
    n2t_scene_destroy(&s);
    CHECK(!memcmp(old, pixels, sizeof pixels));
    n2t_pixels_release(old);
}

static void test_resize_tiles(void)
{
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_commit(&s, 1) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_configure(&s, &(n2t_surface_configure){2, 3, 1}) == 0);
    CHECK(n2t_scene_configure(&s, &(n2t_surface_configure){1, 1, 1}) == 0);
    CHECK(!s.pending.rgba && !s.pending.draw_payload && !s.committed.rgba);

    uint8_t bytes[8] = {51, 52, 53, 54, 61, 62, 63, 64};
    n2t_raster_tile tile = {1, 0, 2, 1, N2T_PIXEL_FORMAT_RGBA8, 8, {bytes, sizeof bytes}};
    CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
    tile.x = 0; /* Partial overlap with the new surface. */
    CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
    tile.y = 2; /* Fits the intermediate size. */
    CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
    tile.x = 1; /* Fits neither historical size. */
    CHECK(n2t_scene_raster_tile(&s, &tile) == -EINVAL);
    tile = (n2t_raster_tile){1, 0, 2, 1, N2T_PIXEL_FORMAT_RGBA8, 8, {bytes, 7}};
    CHECK(n2t_scene_raster_tile(&s, &tile) == -EINVAL);
    tile.stride = 7;
    CHECK(n2t_scene_raster_tile(&s, &tile) == -EINVAL);
    tile.stride = 8;
    tile.pixels.len = 8;
    tile.format = UINT16_MAX;
    CHECK(n2t_scene_raster_tile(&s, &tile) == -EINVAL);
    tile.format = N2T_PIXEL_FORMAT_RGBA8;
    tile.x = -1;
    CHECK(n2t_scene_raster_tile(&s, &tile) == -EINVAL);
    tile.x = 1;
    CHECK(!s.pending.rgba);

    CHECK(n2t_scene_commit(&s, 1) == -EINVAL);
    for (uint64_t seq = 2; seq <= 3; seq++) {
        CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
        CHECK(n2t_scene_commit(&s, seq) == 0);
        CHECK(s.committed_seq == seq && !s.committed.rgba);
    }
    CHECK(n2t_scene_raster_tile(&s, &tile) == 0);
    n2t_raster_tile current = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {bytes, 4}};
    CHECK(n2t_scene_raster_tile(&s, &current) == 0);
    CHECK(n2t_scene_commit(&s, 4) == 0);
    CHECK(!memcmp(s.committed.rgba, bytes, 4));
    CHECK(n2t_scene_raster_tile(&s, &tile) == -EINVAL);
    n2t_scene_destroy(&s);
}

static void test_resize_damage(void)
{
    unsigned before = fd_count();
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    n2t_shm_attach info = {.buffer_id = 1, .offset = 4, .size = 32, .width = 2,
                           .height = 2, .stride = 16, .format = N2T_PIXEL_FORMAT_RGBA8};
    int fd = make_buffer();
    CHECK(n2t_scene_shm_attach(&s, &info, fd) == 0);
    info.buffer_id = 2;
    int live = make_buffer();
    CHECK(n2t_scene_shm_attach(&s, &info, live) == 0);
    n2t_shm_damage damage = {.buffer_id = 1, .x = 1, .w = 1, .h = 2, .sequence = 2};
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(n2t_scene_configure(&s, &(n2t_surface_configure){1, 1, 1}) == 0);
    CHECK(!s.pending.rgba && !s.has_pending_damage);

    n2t_shm_damage bad = damage;
    bad.sequence = 3;
    CHECK(n2t_scene_shm_damage(&s, &bad) == -ENOENT);
    CHECK(!s.has_pending_damage);
    CHECK(ftruncate(fd, 0) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0); /* Release queued. */
    n2t_shm_release release;
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 1);
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    CHECK(!n2t_scene_take_release(&s, &release));
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0); /* Release drained. */

    bad = damage;
    bad.buffer_id = 9;
    CHECK(n2t_scene_shm_damage(&s, &bad) == -ENOENT);
    bad = damage;
    bad.x = 2; /* Within the old surface, beyond the attachment. */
    CHECK(n2t_scene_shm_damage(&s, &bad) == -EINVAL);
    bad.x = 3;
    CHECK(n2t_scene_shm_damage(&s, &bad) == -EINVAL);
    bad.x = 1;
    bad.h = 0;
    CHECK(n2t_scene_shm_damage(&s, &bad) == -EINVAL);
    bad = damage;
    bad.sequence = 3;
    CHECK(n2t_scene_shm_damage(&s, &bad) == -EINVAL);

    damage.x = 0;
    damage.h = 1;
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0); /* Also fits the new surface. */
    CHECK(!s.pending.rgba && !n2t_scene_take_release(&s, &release));
    damage.buffer_id = 2;
    damage.x = 1;
    damage.h = 2;
    CHECK(ftruncate(live, 0) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EIO);
    CHECK(ftruncate(live, 36) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0); /* Live attachment, stale rectangle. */
    CHECK(!s.pending.rgba && !n2t_scene_take_release(&s, &release));
    CHECK(n2t_scene_commit(&s, 3) == -EINVAL);
    CHECK(n2t_scene_commit(&s, 2) == 0);
    CHECK(s.retired_count == 0);
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 2);
    CHECK(fcntl(live, F_GETFD) == -1 && errno == EBADF);
    CHECK(!n2t_scene_take_release(&s, &release) && !s.committed.rgba);
    damage = (n2t_shm_damage){.buffer_id = 1, .w = 1, .h = 1, .sequence = 3};
    CHECK(n2t_scene_shm_damage(&s, &damage) == -ENOENT);

    CHECK(n2t_scene_configure(&s, &(n2t_surface_configure){3, 2, 1}) == 0);
    info.buffer_id = 1;
    CHECK(n2t_scene_shm_attach(&s, &info, make_buffer()) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
    CHECK(n2t_scene_configure(&s, &(n2t_surface_configure){1, 1, 1}) == 0);
    CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 1);
    damage.x = 1;
    damage.h = 2;
    for (damage.sequence = 3; damage.sequence <= 5; damage.sequence++) {
        CHECK(n2t_scene_shm_attach(&s, &info, make_buffer()) == 0);
        CHECK(n2t_scene_shm_damage(&s, &damage) == 0);
        CHECK(n2t_scene_commit(&s, damage.sequence) == 0);
        CHECK(n2t_scene_take_release(&s, &release) && release.buffer_id == 1);
        CHECK(!n2t_scene_take_release(&s, &release) && !s.committed.rgba);
    }
    n2t_scene_discard(&s);
    CHECK(n2t_scene_shm_attach(&s, &info, make_buffer()) == 0);
    CHECK(n2t_scene_shm_damage(&s, &damage) == -EINVAL);
    n2t_scene_destroy(&s);
    CHECK(fd_count() == before);
}

static void hit(n2t_surface *root, float x, float y, n2t_surface *want, float u, float v)
{
    n2t_surface *actual = NULL;
    float local_x, local_y;
    CHECK(n2t_scene_hit_test(root, x, y, &actual, &local_x, &local_y) == 0);
    CHECK(actual == want && local_x == u && local_y == v);
}

static void test_desktop_mapping(void)
{
    n2t_surface nodes[7], *leaf = NULL;
    n2t_surface_create size = {.width = 1001, .height = 1001, .scale = 1};
    for (unsigned i = 0; i < 7; ++i) {
        CHECK(!n2t_scene_init(&nodes[i], i + 1, 1, 42, &size));
        if (i)
            CHECK(!n2t_scene_embed(&nodes[i - 1], &nodes[i],
                                   &(n2t_compose_embed){i + 1, 500, 500, 1, 1, 0}));
    }
    n2t_desktop_layer layer = {.content_w = 37, .content_h = 37, .visible_w = 37, .visible_h = 37};
    float x = -1, y = -1;
    for (unsigned i = 0; i < 2; ++i) {
        n2t_surface *capture = i ? &nodes[6] : NULL;
        CHECK(n2t_scene_map(nodes, &layer, NAN, 0, capture, &leaf, &x, &y) == -EINVAL);
        CHECK(n2t_scene_map(nodes, &layer, 0, INFINITY, capture, &leaf, &x, &y) == -EINVAL);
        CHECK(!leaf && x == -1 && y == -1);
    }
    CHECK(!n2t_scene_map(nodes, &layer, 18.5f, 18.5f, NULL, &leaf, &x, &y));
    CHECK(leaf == &nodes[6] && x == 500.5f && y == 500.5f);
    CHECK(!n2t_scene_map(nodes, &layer, 18.5f, 18.5f, leaf, &leaf, &x, &y));
    CHECK(x == 500.5f && y == 500.5f);
    CHECK(n2t_scene_map(nodes, &layer, -1, 37, NULL, &leaf, &x, &y) == -ENOENT);
    CHECK(!n2t_scene_map(nodes, &layer, -1, 37, leaf, &leaf, &x, &y));
    CHECK(x == 0 && y == nextafterf(1001, 0));
    CHECK(n2t_scene_map(leaf, &layer, 0, 0, nodes, &leaf, &x, &y) == -ENOENT);

    n2t_scene_rect damage = {0, 0, 1001, 1001}, out;
    CHECK(n2t_scene_project(leaf, &layer, damage, &out));
    CHECK(out.x == 18 && out.y == 18 && out.w == 1 && out.h == 1);
    layer.content_w = layer.content_h = layer.visible_w = layer.visible_h = 38;
    CHECK(!n2t_scene_map(nodes, &layer, 19, 19, NULL, &leaf, &x, &y) && leaf == &nodes[6]);
    CHECK(n2t_scene_project(leaf, &layer, damage, &out));
    CHECK(out.x <= 19 && out.x + out.w > 19 && out.y <= 19 && out.y + out.h > 19);
    /* Five shrinks collapse one pixel at 500.5. Magnify across the root's clip edge. */
    CHECK(!n2t_scene_embed(nodes, &nodes[1], &(n2t_compose_embed){2, -1001, -1001, 2002, 2002, 0}));
    CHECK(n2t_scene_project(leaf, &layer, (n2t_scene_rect){500, 500, 1, 1}, &out));
    CHECK(!out.x && !out.y && out.w == 1 && out.h == 1);
    CHECK(n2t_scene_project(leaf, &layer, (n2t_scene_rect){0, 0, 501, 501}, &out));
    CHECK(!out.x && !out.y && out.w == 1 && out.h == 1);
    CHECK(!n2t_scene_project(leaf, &layer, (n2t_scene_rect){0, 0, 500, 500}, &out));
    n2t_surface child;
    CHECK(!n2t_scene_init(&child, 8, 1, 42, &size));
    CHECK(!n2t_scene_embed(leaf, &child, &(n2t_compose_embed){8, 0, 0, 501, 501, 0}));
    n2t_surface *target;
    CHECK(!n2t_scene_hit_test(nodes, 0, 0, &target, &x, &y) && target == &child);
    CHECK(n2t_scene_project(&child, &layer, damage, &out));
    CHECK(!out.x && !out.y && out.w == 1 && out.h == 1);
    CHECK(!n2t_scene_embed(leaf, &child, &(n2t_compose_embed){8, 0, 0, 500, 500, 0}));
    CHECK(!n2t_scene_project(&child, &layer, damage, &out));
    n2t_scene_destroy(&child);
    CHECK(!n2t_scene_project(leaf, &layer, (n2t_scene_rect){1, 1, 0, 1}, &out));
    CHECK(!n2t_scene_embed(&nodes[5], leaf, &(n2t_compose_embed){7, -1, 0, 1, 1, 0}));
    CHECK(!n2t_scene_project(leaf, &layer, damage, &out));
    for (unsigned i = 0; i < 7; ++i)
        n2t_scene_destroy(&nodes[i]);
}

static void test_tree_depth(void)
{
    n2t_surface nodes[65];
    for (unsigned i = 0; i < 65; ++i)
        CHECK(!n2t_scene_init(&nodes[i], i + 1, 1, 42, &small));
    for (unsigned i = 1; i < 63; ++i)
        CHECK(!n2t_scene_embed(&nodes[i - 1], &nodes[i],
                               &(n2t_compose_embed){i + 1, 0, 0, 1, 1, 0}));
    CHECK(!n2t_scene_embed(&nodes[63], &nodes[64], &(n2t_compose_embed){65, 0, 0, 1, 1, 0}));
    n2t_compose_embed pos = {64, 0, 0, 1, 1, 0};
    CHECK(n2t_scene_embed(&nodes[62], &nodes[63], &pos) == -E2BIG);
    CHECK(!nodes[63].parent && nodes[64].parent == &nodes[63]);
    CHECK(!n2t_scene_embed(&nodes[61], &nodes[63], &pos));
    CHECK(!n2t_scene_remove(&nodes[61], 63));
    pos.child_id = 63;
    CHECK(n2t_scene_embed(&nodes[64], &nodes[62], &pos) == -E2BIG);
    for (unsigned i = 0; i < 65; ++i)
        n2t_scene_destroy(&nodes[i]);
}

static void test_tree(void)
{
    n2t_surface a, b, c, d;
    n2t_surface_create size = {.width = 100, .height = 80, .scale = 1};
    CHECK(n2t_scene_init(&a, 1, 1, 42, &size) == 0);
    CHECK(n2t_scene_init(&b, 2, 1, 42, &size) == 0);
    CHECK(n2t_scene_init(&c, 3, 1, 42, &size) == 0);
    CHECK(n2t_scene_init(&d, 4, 1, 42, &size) == 0);
    n2t_compose_embed pa = {1, 0, 0, 100, 80, 0};
    n2t_compose_embed pb = {2, 10, 20, 50, 40, 2};
    n2t_compose_embed pc = {3, 20, 10, 25, 40, 9};
    n2t_compose_embed pd = {4, 20, 25, 50, 20, 2};
    CHECK(n2t_scene_embed(&a, &a, &pa) == -ELOOP);
    CHECK(n2t_scene_embed(&a, &d, &pd) == 0);
    CHECK(n2t_scene_embed(&a, &b, &pb) == 0);
    CHECK(n2t_scene_embed(&b, &a, &pa) == -ELOOP);
    CHECK(n2t_scene_embed(&b, &c, &pc) == 0);
    CHECK(n2t_scene_embed(&c, &a, &pa) == -ELOOP);
    CHECK(n2t_scene_embed(&d, &c, &pc) == -EBUSY);
    n2t_surface *order[4] = {0};
    CHECK(n2t_scene_collect_visible(&a, NULL, 0) == 4);
    CHECK(n2t_scene_collect_visible(&a, order, 2) == 4 && !order[2]);
    CHECK(n2t_scene_collect_visible(&a, order, 4) == 4);
    CHECK(order[0] == &a && order[1] == &b && order[2] == &c && order[3] == &d);
    hit(&a, 25, 30, &d, 10, 20);
    pd.z = -1;
    CHECK(n2t_scene_embed(&a, &d, &pd) == 0);
    CHECK(n2t_scene_collect_visible(&a, order, 4) == 4);
    CHECK(order[0] == &a && order[1] == &d && order[2] == &b && order[3] == &c);
    hit(&a, 25, 30, &c, 40, 20);
    hit(&a, 15, 21, &b, 10, 2);
    hit(&a, 60, 50, &a, 60, 50);
    float x, y;
    n2t_surface *out;
    CHECK(n2t_scene_hit_test(&a, 100, 0, &out, &x, &y) == -ENOENT);
    CHECK(n2t_scene_remove(&a, 4) == 0);
    CHECK(!d.parent && !d.prev && !d.next && !b.prev);
    CHECK(n2t_scene_embed(&a, &d, &pd) == 0);
    n2t_scene_destroy(&b);
    CHECK(!c.parent && !c.prev && !c.next && !c.placement.child_id);
    CHECK(a.first_child == &d && a.last_child == &d && !d.prev && !d.next);
    hit(&a, 25, 30, &d, 10, 20);
    pd = (n2t_compose_embed){4, -9, -9, 10, 10, 0};
    CHECK(n2t_scene_embed(&a, &d, &pd) == 0);
    hit(&a, 0.25f, 0.5f, &d, 92.5f, 76);
    n2t_desktop_layer layer = {.content_w = 100, .content_h = 80, .visible_w = 100, .visible_h = 80};
    CHECK(!n2t_scene_map(&a, &layer, -0.5f, -0.5f, &d, &out, &x, &y));
    CHECK(out == &d && x == 85 && y == 68);
    float edge = nextafterf(1, 0);
    hit(&a, edge, edge, &d, nextafterf(100, 0), nextafterf(80, 0));
    hit(&a, 1, edge, &a, 1, edge);
    hit(&a, edge, 1, &a, edge, 1);
    CHECK(n2t_scene_hit_test(&a, -0.5f, 0, &out, &x, &y) == -ENOENT);
    CHECK(n2t_scene_embed(&a, &c, &pc) == 0);
    n2t_scene_destroy(&a);
    CHECK(!c.parent && !c.prev && !c.next && !d.parent && !d.prev && !d.next);
    CHECK(n2t_scene_collect_visible(&c, NULL, 0) == 1);
    n2t_scene_destroy(&c);
    n2t_scene_destroy(&d);
}

static void viewport(n2t_session *s, uint32_t active, uint32_t w, uint32_t h, float scale)
{
    n2t_resize_event v;
    CHECK(n2t_session_effective_viewport(s, s->root_surface_id, active, &v) == 0);
    CHECK(v.width == w && v.height == h && v.scale == scale);
}

static void test_viewports_and_ack(void)
{
    n2t_session_store store = {0};
    n2t_session *s;
    n2t_surface *root;
    n2t_surface_create size = {.width = 800, .height = 600, .scale = 2};
    CHECK(n2t_session_store_create(&store, "viewports", &s) == 0);
    CHECK(n2t_session_add_surface(s, 42, &size, &root) == 0);
    uint32_t id = root->surface_id;
    n2t_attachment *a = attach(s, 1, id, N2T_CLIENT_ROLE_VIEWER);
    n2t_attachment *b = attach(s, 2, id, N2T_CLIENT_ROLE_VIEWER);
    n2t_attachment *spectator = attach(s, 3, id, N2T_CLIENT_ROLE_SPECTATOR);
    n2t_attachment *plugin = attach(s, 42, id, N2T_CLIENT_ROLE_PLUGIN);
    CHECK(n2t_attachment_resize(plugin, &(n2t_resize_event){1, 1, 1}) == 0);
    CHECK(s->resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT);
    viewport(s, 1, 800, 600, 2);
    CHECK(n2t_attachment_resize(n2t_session_attachment(s, 1, 0),
                                &(n2t_resize_event){400, 300, 1}) == 0);
    viewport(s, 1, 400, 300, 1);
    CHECK(n2t_attachment_resize(a, &(n2t_resize_event){900, 500, 2}) == 0);
    CHECK(n2t_attachment_resize(b, &(n2t_resize_event){700, 800, 1}) == 0);
    n2t_resize_event denied = {600, 400, 0.5f};
    CHECK(n2t_attachment_resize(spectator, &denied) == -EACCES);
    CHECK(!spectator->viewport.width);
    CHECK(n2t_session_attach_client(s, 4, N2T_CLIENT_ROLE_VIEWER, true) == 0);
    CHECK(n2t_session_attach_surface(s, 4, id) == 0);
    n2t_attachment *ro = n2t_session_attachment(s, 4, id);
    CHECK(n2t_attachment_resize(ro, &denied) == -EACCES);
    CHECK(n2t_attachment_resize(n2t_session_attachment(s, 4, 0), &denied) == -EACCES);
    /* Even previously stored viewports must be ignored. */
    ro->viewport = spectator->viewport = denied;
    CHECK(n2t_attachment_resize(a, &(n2t_resize_event){0, 100, 1}) == -EINVAL);
    viewport(s, 1, 900, 500, 2);
    viewport(s, 2, 700, 800, 1);
    viewport(s, 3, 700, 800, 1);
    viewport(s, 4, 700, 800, 1);
    viewport(s, 99, 700, 800, 1);
    n2t_share_policy policy = {.resize_policy = N2T_RESIZE_POLICY_MIN};
    CHECK(n2t_session_set_policy(s, &policy, 0, 0) == 0);
    viewport(s, 1, 700, 500, 1);
    CHECK(n2t_session_detach_client(s, 3, id) == 0);
    CHECK(n2t_session_attachment(s, 3, 0));
    viewport(s, 2, 700, 500, 1);
    CHECK(n2t_session_attach_surface(s, 3, id) == 0);
    policy.resize_policy = N2T_RESIZE_POLICY_FIXED_SCALED;
    CHECK(n2t_session_set_policy(s, &policy, 0, 720) == -EINVAL);
    viewport(s, 2, 700, 500, 1);
    CHECK(n2t_session_set_policy(s, &policy, 1280, 720) == 0);
    viewport(s, 2, 1280, 720, 2);
    viewport(s, 3, 1280, 720, 2);

    CHECK(a->last_acked_seq == 0 && a->max_in_flight == 1);
    CHECK(n2t_attachment_ack(a, &(n2t_frame_ack){8, 4}) == 0);
    CHECK(a->last_acked_seq == 8 && a->max_in_flight == 4);
    CHECK(n2t_attachment_ack(a, &(n2t_frame_ack){7, 9}) == -EINVAL);
    CHECK(a->last_acked_seq == 8 && a->max_in_flight == 4);
    CHECK(n2t_attachment_ack(a, &(n2t_frame_ack){8, 0}) == 0);
    CHECK(a->last_acked_seq == 8 && a->max_in_flight == 0);
    CHECK(n2t_attachment_ack(a, &(n2t_frame_ack){10, 2}) == 0);
    CHECK(a->last_acked_seq == 10 && a->max_in_flight == 2);
    CHECK(!b->last_acked_seq && b->max_in_flight == 1);
    n2t_session_store_destroy(&store);
}

static void test_sequence(void)
{
    n2t_surface s;
    CHECK(n2t_scene_init(&s, 1, 1, 42, &small) == 0);
    CHECK(n2t_scene_commit(&s, 10) == 0);
    stage_frame(&s);
    CHECK(n2t_scene_commit(&s, 10) == -EINVAL);
    CHECK(n2t_scene_commit(&s, 9) == -EINVAL);
    CHECK(s.committed_seq == 10 && !s.committed.draw_payload && !s.committed.rgba);
    CHECK(n2t_scene_commit(&s, UINT64_MAX) == 0);
    check_frame(&s, UINT64_MAX);
    CHECK(n2t_scene_commit(&s, UINT64_MAX) == -EINVAL);
    CHECK(n2t_scene_commit(&s, 0) == -EINVAL);
    CHECK(n2t_scene_commit(&s, 1) == -EINVAL);
    check_frame(&s, UINT64_MAX);
    n2t_scene_destroy(&s);
}

static void test_limits(void)
{
    n2t_session_store store = {.next_session_id = UINT32_MAX, .next_surface_id = UINT32_MAX};
    n2t_session *s, *extra;
    n2t_surface *root, *other;
    CHECK(n2t_session_store_create(&store, NULL, &s) == 0 && s->session_id == UINT32_MAX);
    CHECK(n2t_session_store_create(&store, NULL, &extra) == -EOVERFLOW);
    n2t_surface_create large = small;
    large.width = 16385;
    CHECK(n2t_session_add_surface(s, 42, &large, &other) == -EINVAL);
    large.width = UINT32_MAX / 4 + 1;
    CHECK(n2t_session_add_surface(s, 42, &large, &other) == -EINVAL);
    CHECK(n2t_session_add_surface(s, 42, &small, &root) == 0);
    CHECK(root->surface_id == UINT32_MAX);
    n2t_surface_configure bad = {.width = large.width, .height = 1, .scale = 1};
    CHECK(n2t_scene_configure(root, &bad) == -EINVAL);
    CHECK(n2t_scene_configure(root, &(n2t_surface_configure){1, 16385, 1}) == -EINVAL);
    CHECK(root->width == small.width && root->height == small.height);
    CHECK(!n2t_scene_configure(root, &(n2t_surface_configure){16384, 1, 1}));
    CHECK(n2t_session_remove_surface(s, UINT32_MAX) == 0);
    CHECK(n2t_session_add_surface(s, 42, &small, &other) == -EOVERFLOW);
    n2t_session_store_destroy(&store);
    CHECK(n2t_session_store_create(&store, NULL, &extra) == -EOVERFLOW);
}

enum { REPLAY_TIMEOUT = 3000, REPLAY_LIMIT = 62 };

static void *serve_replay(void *server)
{
    CHECK(n2t_server_run(server) == 0);
    return NULL;
}

static n2t_client *replay_peer(n2t_server *server)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *a = n2t_transport_stdio_open(up[0], down[1]);
    n2t_transport *b = n2t_transport_stdio_open(down[0], up[1]);
    CHECK(a && b && n2t_server_add_client(server, a, N2T_CONN_RAW) == 0);
    n2t_client *c = n2t_client_from_transport(b);
    CHECK(c);
    return c;
}

static int replay_message(n2t_client *c, uint16_t op, uint32_t id, const uint8_t **data)
{
    n2t_header h;
    size_t len;
    int fd;
    CHECK(n2t_client_step(c, REPLAY_TIMEOUT) == 1);
    CHECK(n2t_client_poll_frame(c, &h, data, &len, &fd) == 1);
    if (h.opcode != op)
        fprintf(stderr, "Expected %s, received %s\n", n2t_opcode_name(op),
                n2t_opcode_name(h.opcode));
    CHECK(h.opcode == op && h.target_id == id && fd == -1 && h.payload_len == len);
    CHECK(h.flags == (op == N2T_OP_FRAME_COMMIT ? N2T_FLAG_END_OF_FRAME : 0));
    return len;
}

static void replay_barrier(n2t_client *c)
{
    const uint8_t *data;
    CHECK(n2t_client_session_list(c) == 0);
    replay_message(c, N2T_OP_SESSION_LIST_REPLY, 0, &data);
}

static void replay_geometry(n2t_client *c, uint32_t id, uint32_t w, uint32_t h, bool snapshot)
{
    const uint8_t *data;
    n2t_surface_configure m;
    int len = replay_message(c, N2T_OP_SURFACE_CONFIGURE, id, &data);
    CHECK(n2t_decode_surface_configure(&m, data, len) == len);
    CHECK(m.width == w && m.height == h && m.scale == 1);
    if (snapshot)
        replay_message(c, N2T_OP_SURFACE_TITLE, id, &data);
}

static void replay_commit(n2t_client *c, uint32_t id, uint64_t seq)
{
    const uint8_t *data;
    n2t_frame_commit m;
    int len = replay_message(c, N2T_OP_FRAME_COMMIT, id, &data);
    CHECK(n2t_decode_frame_commit(&m, data, len) == len && m.sequence == seq);
}

/* Require exactly the expected pixels in row order, including tile splits. */
static size_t replay_region(n2t_client *c, uint32_t id, const uint8_t *image,
                            uint32_t width, n2t_scene_rect rect)
{
    size_t wire_bytes = 0;
    for (uint32_t offset = 0; offset < rect.w * rect.h;) {
        const uint8_t *data;
        n2t_raster_tile t;
        int len = replay_message(c, N2T_OP_RASTER_TILE, id, &data);
        CHECK(len <= (int)n2t_client_get_info(c)->max_payload_len);
        CHECK(n2t_decode_raster_tile(&t, data, len) == len);
        uint32_t x = offset % rect.w, y = offset / rect.w;
        CHECK(t.x == (int32_t)(rect.x + x) && t.y == (int32_t)(rect.y + y));
        CHECK(t.w && t.w <= rect.w - x && t.h && t.h <= rect.h - y);
        CHECK(t.h == 1 || t.w == rect.w);
        CHECK(t.format == N2T_PIXEL_FORMAT_RGBA8 && t.stride == t.w * 4 &&
              t.pixels.len == t.stride * t.h);
        for (uint32_t row = 0; row < t.h; ++row) {
            const uint8_t *expected = image + ((size_t)(t.y + row) * width + t.x) * 4;
            CHECK(!memcmp(t.pixels.data + row * t.stride, expected, t.stride));
        }
        offset += t.w * t.h;
        wire_bytes += N2T_HEADER_SIZE + len;
    }
    return wire_bytes;
}

static size_t replay_raster(n2t_client *c, uint32_t id, const uint8_t *image,
                            uint32_t width, n2t_scene_rect rect, uint64_t seq)
{
    size_t wire_bytes = replay_region(c, id, image, width, rect);
    replay_commit(c, id, seq);
    return wire_bytes;
}

static void replay_patch(n2t_client *owner, uint32_t id, uint8_t *image, uint32_t width,
                         n2t_scene_rect rect, uint8_t value)
{
    uint8_t data[36];
    size_t row_bytes = rect.w * 4;
    CHECK(row_bytes * rect.h <= sizeof data);
    for (uint32_t y = 0; y < rect.h; ++y) {
        memset(data + y * row_bytes, value + y, row_bytes);
        memcpy(image + ((size_t)(rect.y + y) * width + rect.x) * 4,
               data + y * row_bytes, row_bytes);
    }
    n2t_raster_tile t = {rect.x, rect.y, rect.w, rect.h, N2T_PIXEL_FORMAT_RGBA8,
                        row_bytes, {data, row_bytes * rect.h}};
    CHECK(n2t_client_send_raster_tile(owner, id, &t, 0) == 0);
}

static void test_viewer_raster_damage(uint32_t limit)
{
    const uint64_t caps = N2T_CAP_RASTER_TILE;
    n2t_server_config cfg = {.max_clients = 3, .max_surfaces = 1,
                             .max_payload_len = limit};
    n2t_server *server = n2t_server_create(&cfg);
    CHECK(server);
    n2t_client *owner = replay_peer(server), *viewer = replay_peer(server);
    n2t_client *reconnected = replay_peer(server);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, serve_replay, server) == 0);
    CHECK(n2t_client_handshake(owner, N2T_CLIENT_ROLE_PLUGIN, caps, "owner") == 0);
    CHECK(n2t_client_handshake(viewer, N2T_CLIENT_ROLE_VIEWER, caps, "viewer") == 0);
    CHECK(n2t_client_session_create(owner, "r") == 0);
    const uint8_t *data;
    n2t_session_create session;
    int len = replay_message(owner, N2T_OP_SESSION_CREATE, 0, &data);
    CHECK(n2t_decode_session_create(&session, data, len) == len);
    uint32_t room = session.session_id;
    enum { W = 11, H = 5 };
    CHECK(n2t_client_surface_create(owner, room, W, H, 1) == 0);
    n2t_surface_create surface;
    len = replay_message(owner, N2T_OP_SURFACE_CREATE, room, &data);
    CHECK(n2t_decode_surface_create(&surface, data, len) == len);
    uint32_t id = surface.surface_id;
    CHECK(n2t_client_session_attach(viewer, room, false) == 0);
    replay_geometry(viewer, id, W, H, true);

    uint8_t image[W * H * 4] = {0};
    n2t_scene_rect full = {0, 0, W, H};
    replay_patch(owner, id, image, W, (n2t_scene_rect){2, 1, 2, 2}, 12);
    CHECK(n2t_client_frame_commit(owner, id, 1) == 0);
    replay_barrier(owner);
    size_t full_bytes = replay_raster(viewer, id, image, W, full, 1);
    CHECK(n2t_client_frame_ack(viewer, id, 1, 2) == 0);
    replay_barrier(viewer);

    /* Sending a retained pixel in the gap is cheaper than an extra header. */
    replay_patch(owner, id, image, W, (n2t_scene_rect){0, 0, 1, 1}, 31);
    replay_patch(owner, id, image, W, (n2t_scene_rect){2, 0, 1, 1}, 32);
    CHECK(n2t_client_frame_commit(owner, id, 2) == 0);
    replay_barrier(owner);
    CHECK(replay_raster(viewer, id, image, W, (n2t_scene_rect){0, 0, 3, 1}, 2) == 50);
    CHECK(n2t_client_frame_ack(viewer, id, 2, 2) == 0);
    replay_barrier(viewer);

    /* Two strided regions need different packing sizes. Read the
     * overwritten pixel from the final image, including its alpha. */
    n2t_scene_rect left = {0, 0, 2, 2}, right = {8, 2, 3, 3};
    replay_patch(owner, id, image, W, left, 36);
    replay_patch(owner, id, image, W, right, 40);
    replay_patch(owner, id, image, W, (n2t_scene_rect){1, 1, 1, 1}, 49);
    CHECK(n2t_client_frame_commit(owner, id, 3) == 0);
    replay_barrier(owner);
    CHECK(replay_region(viewer, id, image, W, left) == 54);
    CHECK(replay_raster(viewer, id, image, W, right, 3) == 74);
    CHECK(n2t_client_frame_ack(viewer, id, 3, 2) == 0);
    replay_barrier(viewer);

    /* A 4 by 3 box needs two tiles only at the smaller limit.
     * Producer sequence IDs need only increase. */
    replay_patch(owner, id, image, W, (n2t_scene_rect){2, 1, 1, 1}, 33);
    replay_patch(owner, id, image, W, (n2t_scene_rect){4, 2, 2, 2}, 45);
    CHECK(n2t_client_frame_commit(owner, id, 7) == 0);
    replay_barrier(owner);
    if (limit == REPLAY_LIMIT) {
        size_t bytes = replay_region(viewer, id, image, W, (n2t_scene_rect){2, 1, 1, 1});
        bytes += replay_raster(viewer, id, image, W, (n2t_scene_rect){4, 2, 2, 2}, 7);
        CHECK(bytes == 96 && full_bytes == 600);
    } else {
        CHECK(replay_raster(viewer, id, image, W, (n2t_scene_rect){2, 1, 4, 3}, 7) == 86);
        CHECK(full_bytes == 258);
    }

    /* Credit remains, but commit 7 is still outstanding. */
    replay_patch(owner, id, image, W, (n2t_scene_rect){0, 4, 1, 1}, 60);
    CHECK(n2t_client_frame_commit(owner, id, 8) == 0);
    replay_barrier(owner);
    CHECK(replay_raster(viewer, id, image, W, full, 8) == full_bytes);
    CHECK(n2t_client_frame_ack(viewer, id, 8, 0) == 0);
    replay_barrier(viewer);

    replay_patch(owner, id, image, W, (n2t_scene_rect){2, 0, 1, 1}, 61);
    CHECK(n2t_client_frame_commit(owner, id, 9) == 0);
    replay_patch(owner, id, image, W, (n2t_scene_rect){3, 0, 1, 1}, 62);
    CHECK(n2t_client_frame_commit(owner, id, 10) == 0);
    replay_barrier(owner);
    CHECK(n2t_client_step(viewer, 0) == 0);
    CHECK(n2t_client_frame_ack(viewer, id, 8, 1) == 0);
    replay_geometry(viewer, id, W, H, true);
    CHECK(replay_raster(viewer, id, image, W, full, 10) == full_bytes);
    CHECK(n2t_client_frame_ack(viewer, id, 10, 1) == 0);

    CHECK(n2t_client_send_resize(viewer, id, 9, 4, 1) == 0);
    replay_geometry(viewer, id, 9, 4, false);
    replay_geometry(owner, id, 9, 4, false);
    replay_message(owner, N2T_OP_RESIZE_EVENT, id, &data);
    memset(image, 0, sizeof image);
    replay_patch(owner, id, image, 9, (n2t_scene_rect){2, 1, 1, 1}, 70);
    CHECK(n2t_client_frame_commit(owner, id, 11) == 0);
    replay_barrier(owner);
    full = (n2t_scene_rect){0, 0, 9, 4};
    replay_raster(viewer, id, image, 9, full, 11);
    CHECK(n2t_client_frame_ack(viewer, id, 11, 1) == 0);
    replay_barrier(viewer);

    CHECK(n2t_client_frame_commit(owner, id, 12) == 0);
    replay_barrier(owner);
    replay_commit(viewer, id, 12);
    CHECK(n2t_client_frame_ack(viewer, id, 12, 1) == 0);
    replay_barrier(viewer);
    n2t_scene_rect last = {3, 2, 1, 1};
    replay_patch(owner, id, image, 9, last, 80);
    CHECK(n2t_client_frame_commit(owner, id, 13) == 0);
    replay_barrier(owner);
    CHECK(replay_raster(viewer, id, image, 9, last, 13) == 42);
    n2t_client_destroy(viewer);

    CHECK(n2t_client_handshake(reconnected, N2T_CLIENT_ROLE_VIEWER, caps, "viewer") == 0);
    CHECK(n2t_client_session_attach(reconnected, room, false) == 0);
    replay_geometry(reconnected, id, 9, 4, true);
    replay_raster(reconnected, id, image, 9, full, 13);

    /* Two distant pixels used to produce a 510 by 510 crop. */
    enum { BIG = 512 };
    CHECK(n2t_client_frame_ack(reconnected, id, 13, 1) == 0);
    CHECK(n2t_client_send_resize(reconnected, id, BIG, BIG, 1) == 0);
    replay_geometry(reconnected, id, BIG, BIG, false);
    replay_geometry(owner, id, BIG, BIG, false);
    replay_message(owner, N2T_OP_RESIZE_EVENT, id, &data);
    uint8_t *large = calloc(BIG * BIG, 4);
    CHECK(large);
    full = (n2t_scene_rect){0, 0, BIG, BIG};
    last = (n2t_scene_rect){BIG - 2, BIG - 2, 1, 1};
    replay_patch(owner, id, large, BIG, last, 90);
    CHECK(n2t_client_frame_commit(owner, id, 14) == 0);
    replay_barrier(owner);
    size_t snapshot = replay_raster(reconnected, id, large, BIG, full, 14);
    CHECK(snapshot == (limit == REPLAY_LIMIT ? 2157568 : 1048652));
    CHECK(n2t_client_frame_ack(reconnected, id, 14, 1) == 0);
    replay_barrier(reconnected);
    replay_patch(owner, id, large, BIG, (n2t_scene_rect){1, 1, 1, 1}, 91);
    replay_patch(owner, id, large, BIG, last, 92);
    CHECK(n2t_client_frame_commit(owner, id, 15) == 0);
    replay_barrier(owner);
    size_t sparse = replay_region(reconnected, id, large, BIG, (n2t_scene_rect){1, 1, 1, 1});
    sparse += replay_raster(reconnected, id, large, BIG, last, 15);
    CHECK(sparse == 84);
    CHECK(n2t_client_frame_ack(reconnected, id, 15, 1) == 0);
    replay_barrier(reconnected);

    /* A ninth distant write must not turn a tight cluster into a
     * 401 by 401 crop. Repeat with the distant write arriving first. */
    enum { RIGHT = 15 };
    n2t_scene_rect far = {RIGHT + 400, 401, 1, 1};
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass)
            replay_patch(owner, id, large, BIG, far, 95);
        for (unsigned i = 0; i < 8; ++i)
            replay_patch(owner, id, large, BIG, (n2t_scene_rect){RIGHT - 2 * i, 1, 1, 1},
                         100 + i + pass);
        if (!pass)
            replay_patch(owner, id, large, BIG, far, 93);
        CHECK(n2t_client_frame_commit(owner, id, 16 + pass) == 0);
        replay_barrier(owner);
        size_t bytes = 0;
        if (pass)
            bytes += replay_region(reconnected, id, large, BIG, far);
        if (limit == REPLAY_LIMIT) {
            bytes += replay_region(reconnected, id, large, BIG, (n2t_scene_rect){7, 1, 9, 1});
            bytes += replay_region(reconnected, id, large, BIG, (n2t_scene_rect){1, 1, 5, 1});
        } else {
            bytes += replay_region(reconnected, id, large, BIG, (n2t_scene_rect){1, 1, 15, 1});
        }
        if (!pass)
            bytes += replay_region(reconnected, id, large, BIG, far);
        CHECK(bytes == (limit == REPLAY_LIMIT ? 174 : 140));
        replay_commit(reconnected, id, 16 + pass);
        CHECK(n2t_client_frame_ack(reconnected, id, 16 + pass, 1) == 0);
        replay_barrier(reconnected);
    }

    /* A genuinely dense crop crosses high water at the smaller limit.
     * Replace the scene before draining and check the trailing region. */
    n2t_scene_rect dense = {100, 1, 405, 405}, first = {1, 1, 1, 1};
    /* Keep the entire upload from sharing the commit barrier's timeout. */
    for (unsigned y = dense.y; y < dense.y + dense.h; ++y) {
        for (unsigned x = dense.x; x < dense.x + dense.w; x += 9)
            replay_patch(owner, id, large, BIG, (n2t_scene_rect){x, y, 9, 1}, x + y);
        if ((y - dense.y + 1) % 32 == 0)
            CHECK(n2t_client_flush(owner, REPLAY_TIMEOUT) == 0);
    }
    replay_patch(owner, id, large, BIG, first, 93);
    CHECK(n2t_client_flush(owner, REPLAY_TIMEOUT) == 0);
    CHECK(n2t_client_frame_commit(owner, id, 18) == 0);
    replay_barrier(owner);
    replay_patch(owner, id, large, BIG, first, 94);
    CHECK(n2t_client_frame_commit(owner, id, 19) == 0);
    replay_barrier(owner);
    uint8_t *first_pixel = large + (BIG + 1) * 4;
    memset(first_pixel, 93, 4);
    size_t crop = replay_region(reconnected, id, large, BIG, dense);
    CHECK(limit != REPLAY_LIMIT || crop > 1024 * 1024);
    CHECK(replay_raster(reconnected, id, large, BIG, first, 18) == 42);
    memset(first_pixel, 94, 4);
    CHECK(n2t_client_frame_ack(reconnected, id, 18, 1) == 0);
    replay_geometry(reconnected, id, BIG, BIG, true);
    CHECK(replay_raster(reconnected, id, large, BIG, first, 19) == 42);

    if (limit == N2T_MAX_PAYLOAD_LEN) {
        /* Submit two coarse tiles over existing content. The second crop
         * needs both interior rows to find its horizontal extremes. */
        CHECK(n2t_client_frame_ack(reconnected, id, 19, 1) == 0);
        replay_barrier(reconnected);
        large[(17 * BIG + 29) * 4 + 3] ^= 1;
        large[(330 * BIG + 350) * 4] ^= 1;
        large[(331 * BIG + 342) * 4] ^= 1;
        large[(333 * BIG + 358) * 4] ^= 1;
        large[(335 * BIG + 351) * 4] ^= 1;
        for (unsigned pos = 0; pos <= 320; pos += 320) {
            uint8_t block[64 * 64 * 4];
            for (unsigned row = 0; row < 64; ++row)
                memcpy(block + row * 256, large + ((pos + row) * BIG + pos) * 4, 256);
            n2t_raster_tile t = {pos, pos, 64, 64, N2T_PIXEL_FORMAT_RGBA8,
                                 256, {block, sizeof block}};
            CHECK(n2t_client_send_raster_tile(owner, id, &t, 0) == 0);
        }
        CHECK(n2t_client_frame_commit(owner, id, 20) == 0);
        replay_barrier(owner);
        CHECK(replay_region(reconnected, id, large, BIG, (n2t_scene_rect){29, 17, 1, 1}) == 42);
        CHECK(replay_raster(reconnected, id, large, BIG,
                            (n2t_scene_rect){342, 330, 17, 6}, 20) == 446);
    }
    free(large);
    n2t_server_stop(server);
    CHECK(pthread_join(thread, NULL) == 0);
    n2t_server_destroy(server);
    n2t_client_destroy(reconnected);
    n2t_client_destroy(owner);
}

int main(void)
{
    test_persistence();
    test_atomic_frame();
    test_shared_pixels();
    test_shm();
    test_damage_lifetime();
    test_contiguous_damage();
    test_padded_replacement();
    test_row_replacement();
    test_resize_tiles();
    test_resize_damage();
    test_tree();
    test_desktop_mapping();
    test_tree_depth();
    test_viewports_and_ack();
    test_sequence();
    test_limits();
    test_viewer_raster_damage(REPLAY_LIMIT);
    test_viewer_raster_damage(N2T_MAX_PAYLOAD_LEN);
    puts("PASS persistence, atomic layers, SHM, resize races, composition, viewports, ACKs, sequences and limits");
    puts("PASS viewer raster damage replay, in-flight fallback, resize and reconnect");
    return EXIT_SUCCESS;
}
