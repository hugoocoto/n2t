#include "n2t_client.h"
#include "n2t_compress.h"
#include "n2t_management_internal.h"

#include <fcntl.h>
#include <jni.h>
#include <math.h>
#include <poll.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

enum { MAX_SESSIONS = 1024, MAX_SESSION_NAME = 1024 };
enum { MAX_SIDE = 16384, MAX_PIXELS = 4096 * 4096, STEP_FRAMES = 8 };

typedef struct {
    n2t_client *client;
    int wake;
    uint32_t session, root;
    bool read_only, desktop;
    jmethodID configure, draw, raster, embed, remove, destroy, commit, title, clipboard, policy, caps;
    jmethodID scene, stream, desktop_error, state, result, pong, flushed;
#ifndef NDEBUG
    jmethodID probe_receive;
#endif
} viewer;

static bool callbacks(JNIEnv *env, jobject self, viewer *v)
{
    jclass cls = (*env)->GetObjectClass(env, self);
    if (!cls) return false;
#define LOOKUP(field, name, signature) \
    if (!(v->field = (*env)->GetMethodID(env, cls, name, signature))) return false
    LOOKUP(configure, "onConfigure", "(IIIFZ)V");
    LOOKUP(draw, "onDraw", "(I[B)V");
    LOOKUP(raster, "onRaster", "(IIIII[I)V");
    LOOKUP(embed, "onEmbed", "(I[B)V");
    LOOKUP(remove, "onRemove", "(II)V");
    LOOKUP(destroy, "onDestroy", "(I)V");
    LOOKUP(commit, "onCommit", "(I)V");
    LOOKUP(title, "onTitle", "(I[B)V");
    LOOKUP(clipboard, "onClipboard", "(I[B)V");
    LOOKUP(policy, "onReadOnly", "(Z)V");
    LOOKUP(caps, "onCapabilities", "(ZI)V");
    LOOKUP(pong, "onPong", "(J)V");
    LOOKUP(flushed, "onFlushed", "()V");
#ifndef NDEBUG
    LOOKUP(probe_receive, "onProbeReceive", "(J)V");
#endif
    if (v->desktop) {
        LOOKUP(scene, "onDesktopScene", "(I[B)V");
        LOOKUP(stream, "hasDesktopStream", "(I)Z");
        LOOKUP(desktop_error, "onDesktopError", "(I)V");
        LOOKUP(state, "onMobileState", "(JJLjava/lang/String;J[B)V");
        LOOKUP(result, "onMobileResult", "(IIJLjava/lang/String;)V");
    }
#undef LOOKUP
    return true;
}

static bool decode_key(JNIEnv *env, jstring input, uint8_t out[32])
{
    if (!input || (*env)->GetStringLength(env, input) != 64 ||
        (*env)->GetStringUTFLength(env, input) != 64) return false;
    char hex[65];
    (*env)->GetStringUTFRegion(env, input, 0, 64, hex);
    bool ok = !(*env)->ExceptionCheck(env) &&
              !sodium_hex2bin(out, 32, hex, 64, NULL, NULL, NULL);
    sodium_memzero(hex, sizeof hex);
    return ok;
}

static void release(viewer *v)
{
    if (!v) return;
    if (v->wake >= 0) close(v->wake);
    n2t_client_destroy(v->client);
    free(v);
}

static void connection_error(JNIEnv *env, bool secure_setup, const char *error)
{
    if ((*env)->ExceptionCheck(env)) return;
    jclass exception = (*env)->FindClass(env, secure_setup
        ? "org/n2t/android/NativeClient$SecureConnectionException"
        : "java/lang/IllegalStateException");
    if (exception) (*env)->ThrowNew(env, exception, error);
}

JNIEXPORT jlong JNICALL Java_org_n2t_android_NativeClient_nativeConnect(
    JNIEnv *env, jclass cls, jstring host, jint port, jstring pin, jstring psk)
{
    viewer *v = calloc(1, sizeof *v);
    if (v) v->wake = -1;
    n2t_keypair local;
    uint8_t public_key[32], secret[32];
    bool secure_setup = false;
    const char *error = "Invalid connection settings";
    if (!v || !host || port <= 0 || port > UINT16_MAX ||
        !decode_key(env, pin, public_key) || !decode_key(env, psk, secret)) goto fail;

    jsize len = (*env)->GetStringLength(env, host);
    char address[256] = {0};
    if (!len || len >= (jsize)sizeof address || (*env)->GetStringUTFLength(env, host) != len)
        goto fail;
    (*env)->GetStringUTFRegion(env, host, 0, len, address);
    if ((*env)->ExceptionCheck(env)) goto fail;
    for (int i = 0; i < len; ++i)
        if (address[i] <= ' ' || address[i] == 127) goto fail;

    secure_setup = true;
    error = "Unable to establish a secure connection";
    if (n2t_crypto_keypair(&local)) goto fail;
    n2t_client_crypto keys = {&local, public_key, secret};
    v->client = n2t_client_connect_tcp(address, port, &keys);
    sodium_memzero(&local, sizeof local);
    sodium_memzero(secret, sizeof secret);
    if (!v->client) goto fail;
    return (jlong)(intptr_t)v;

fail:
    sodium_memzero(&local, sizeof local);
    sodium_memzero(secret, sizeof secret);
    release(v);
    connection_error(env, secure_setup, error);
    return 0;
}

JNIEXPORT jlong JNICALL Java_org_n2t_android_NativeClient_nativeFromFd(
    JNIEnv *env, jclass cls, jint fd)
{
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (copy < 0) return 0;
    n2t_transport *transport = n2t_transport_stdio_open(copy, copy);
    if (!transport) {
        close(copy);
        return 0;
    }
    viewer *v = calloc(1, sizeof *v);
    if (v) {
        v->wake = -1;
        v->client = n2t_client_from_transport(transport);
    }
    if (!v || !v->client) {
        n2t_transport_destroy(transport);
        free(v);
        return 0;
    }
    return (jlong)(intptr_t)v;
}

JNIEXPORT void JNICALL Java_org_n2t_android_NativeClient_nativeStart(
    JNIEnv *env, jclass cls, jlong handle, jboolean ssh, jobject desktop, jboolean read_only)
{
    viewer *v = (viewer *)(intptr_t)handle;
    uint64_t render = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE | N2T_CAP_REMOTE_REPLAY;
    uint64_t caps = render | N2T_CAP_SHARING | N2T_CAP_RGB8_REPLAY | N2T_CAP_LZ4 | N2T_CAP_ZSTD |
                    N2T_CAP_DRAW_ZSTD | N2T_CAP_SCROLL_GESTURES;
    if (desktop) caps |= N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_MOBILE_WORKSPACE;
    enum n2t_client_role role = desktop && read_only ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
    if (!v || n2t_client_handshake(v->client, role, caps, "n2t-android")) {
        connection_error(env, !ssh, desktop ? "Unable to open the headless workspace. Check the host version." :
                                    ssh ? "Unable to reach the n2t bridge over SSH" :
                                          "Unable to establish a secure connection");
    } else if (desktop) {
        uint64_t required = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_MOBILE_WORKSPACE | render;
        if ((n2t_client_get_info(v->client)->caps & required) != required) {
            connection_error(env, false, "This host does not support mobile workspaces. Update n2t on the host.");
            return;
        }
        v->desktop = true;
        if (!callbacks(env, desktop, v)) connection_error(env, false, "Unable to initialize workspace output");
    } else if (n2t_client_session_list(v->client))
        connection_error(env, false, "Unable to request the session list");
}

JNIEXPORT void JNICALL Java_org_n2t_android_NativeClient_nativeClose(
    JNIEnv *env, jclass cls, jlong handle)
{
    release((viewer *)(intptr_t)handle);
}

static int poll_frame(viewer *v, n2t_header *h, const uint8_t **data, size_t *len)
{
    int fd;
    int rc = n2t_client_poll_frame(v->client, h, data, len, &fd);
    if (fd < 0) return rc;
    close(fd);
    return -EPROTO;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeReadSessions(
    JNIEnv *env, jclass cls, jlong handle, jobject sessions, jint timeout_ms)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!v || v->desktop || v->session || timeout_ms < 0) return -EINVAL;
    int rc = n2t_client_step(v->client, timeout_ms);
    if (rc <= 0) return rc;
    n2t_header h;
    const uint8_t *data;
    size_t len;
    n2t_session_list_reply list;
    if (poll_frame(v, &h, &data, &len) != 1 ||
        h.opcode != N2T_OP_SESSION_LIST_REPLY || h.target_id || h.flags ||
        len > 4 + MAX_SESSIONS * (12 + MAX_SESSION_NAME) ||
        n2t_decode_session_list_reply(&list, data, len) != (int)len) return -EPROTO;

    jclass type = (*env)->GetObjectClass(env, sessions);
    if (!type) return -ENOMEM;
    jmethodID add = (*env)->GetMethodID(env, type, "add", "(J[BJ)V");
    if (!add) return -EINVAL;
    n2t_bytes rows = list.sessions;
    for (unsigned count = 0; rows.len; ++count) {
        if (count >= MAX_SESSIONS) return -EMSGSIZE;
        n2t_session_info row;
        int n = n2t_decode_session_info(&row, rows.data, rows.len);
        if (n <= 0 || !row.session_id || row.name.len > MAX_SESSION_NAME ||
            !n2t_valid_text(row.name)) return -EPROTO;
        jbyteArray name = (*env)->NewByteArray(env, row.name.len);
        if (!name) return -ENOMEM;
        (*env)->SetByteArrayRegion(env, name, 0, row.name.len, (const jbyte *)row.name.data);
        if (!(*env)->ExceptionCheck(env))
            (*env)->CallVoidMethod(env, sessions, add, (jlong)row.session_id, name, (jlong)row.clients);
        (*env)->DeleteLocalRef(env, name);
        if ((*env)->ExceptionCheck(env)) return -ECANCELED;
        rows.data += n;
        rows.len -= n;
    }
    return 1;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeAttach(
    JNIEnv *env, jobject self, jlong handle, jlong session)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!v || v->desktop || v->session || session <= 0 || session > UINT32_MAX || !callbacks(env, self, v))
        return -EINVAL;
    v->session = (uint32_t)session;
    return n2t_client_session_attach(v->client, v->session, false);
}

static bool valid_size(uint32_t w, uint32_t h, float scale)
{
    return w && h && w <= MAX_SIDE && h <= MAX_SIDE && w * h <= MAX_PIXELS &&
           isfinite(scale) && scale > 0;
}

static int send_bytes(JNIEnv *env, jobject self, jmethodID method, jint id,
                      const void *data, size_t len)
{
    if (len > N2T_MAX_PAYLOAD_LEN) return -EMSGSIZE;
    jbyteArray bytes = (*env)->NewByteArray(env, len);
    if (!bytes) return -ENOMEM;
    if (len) (*env)->SetByteArrayRegion(env, bytes, 0, len, data);
    if (!(*env)->ExceptionCheck(env)) (*env)->CallVoidMethod(env, self, method, id, bytes);
    (*env)->DeleteLocalRef(env, bytes);
    return (*env)->ExceptionCheck(env) ? -ECANCELED : 0;
}

static int raster(JNIEnv *env, jobject self, viewer *v, n2t_header h, const n2t_raster_tile *t)
{
    const n2t_client_info *info = n2t_client_get_info(v->client);
    if (!(info->caps & N2T_CAP_RASTER_TILE) ||
        (h.flags == N2T_FLAG_COMPRESSED_LZ4 && !(info->caps & N2T_CAP_LZ4)) ||
        (h.flags == N2T_FLAG_COMPRESSED_ZSTD && !(info->caps & N2T_CAP_ZSTD))) return -EPROTO;
    bool rgb = t->format == N2T_PIXEL_FORMAT_RGB8;
    bool bgra = t->format == N2T_PIXEL_FORMAT_BGRA8;
    unsigned bpp = rgb ? 3 : 4;
    if ((!rgb && !bgra && t->format != N2T_PIXEL_FORMAT_RGBA8) ||
        !valid_size(t->w, t->h, 1) || t->x < 0 || t->y < 0 ||
        t->x + t->w > MAX_SIDE || t->y + t->h > MAX_SIDE || t->stride < t->w * bpp)
        return -EPROTO;
    if (t->stride > info->max_payload_len / t->h) return -EMSGSIZE;
    size_t size = t->stride * t->h;
    const uint8_t *pixels = t->pixels.data;
    uint8_t *decoded = NULL;
    if (h.flags) {
        decoded = malloc(size);
        if (!decoded) return -ENOMEM;
        int n = n2t_raster_decompress(h.flags, decoded, size, pixels, t->pixels.len);
        if (n != (int)size) {
            free(decoded);
            return n < 0 ? n : -EPROTO;
        }
        pixels = decoded;
    } else if (t->pixels.len != size) return -EPROTO;

    jintArray array = (*env)->NewIntArray(env, t->w * t->h);
    jint *argb = array ? (*env)->GetIntArrayElements(env, array, NULL) : NULL;
    if (!argb) {
        free(decoded);
        return -ENOMEM;
    }
    for (uint32_t y = 0; y < t->h; ++y) {
        const uint8_t *p = pixels + y * t->stride;
        for (uint32_t x = 0; x < t->w; ++x, p += bpp) {
            uint32_t a = rgb ? 255 : p[3];
            argb[y * t->w + x] = (jint)((a << 24) | (p[bgra ? 2 : 0] << 16) |
                                       (p[1] << 8) | p[bgra ? 0 : 2]);
        }
    }
    free(decoded);
    (*env)->ReleaseIntArrayElements(env, array, argb, 0);
    (*env)->CallVoidMethod(env, self, v->raster, (jint)h.target_id, t->x, t->y,
                           (jint)t->w, (jint)t->h, array);
    (*env)->DeleteLocalRef(env, array);
    return (*env)->ExceptionCheck(env) ? -ECANCELED : 0;
}

static int mobile_frame(JNIEnv *env, jobject self, viewer *v, n2t_header h,
                        const uint8_t *data, size_t len)
{
    if (!v->desktop || h.target_id || h.flags ||
        !(n2t_client_get_info(v->client)->caps & N2T_CAP_MOBILE_WORKSPACE)) return -EPROTO;
    n2t_mobile_state state;
    n2t_mobile_result result;
    bool snapshot = h.opcode == N2T_OP_MOBILE_STATE;
    if (snapshot) {
        if (n2t_decode_mobile_state(&state, data, len) != (int)len || !state.sequence ||
            state.body.len > N2T_MOBILE_STATE_BYTES ||
            (!state.session_id && state.input_epoch)) return -EPROTO;
    } else if (n2t_decode_mobile_result(&result, data, len) != (int)len || !result.request_id)
        return -EPROTO;
    uint32_t session = snapshot ? state.session_id : result.session_id;
    n2t_string launch = snapshot ? state.launch_id : result.launch_id;
    if (launch.len != (session ? 32 : 0)) return -EPROTO;
    char token[33] = {0};
    for (unsigned i = 0; i < launch.len; ++i) {
        char ch = launch.data[i];
        if (!(ch >= '0' && ch <= '9') && !(ch >= 'a' && ch <= 'f')) return -EPROTO;
        token[i] = ch;
    }
    jstring value = (*env)->NewStringUTF(env, token);
    if (!value) return -ENOMEM;
    if (snapshot) {
        jbyteArray body = (*env)->NewByteArray(env, state.body.len);
        if (!body) return -ENOMEM;
        (*env)->SetByteArrayRegion(env, body, 0, state.body.len, (const jbyte *)state.body.data);
        if (!(*env)->ExceptionCheck(env))
            (*env)->CallVoidMethod(env, self, v->state, (jlong)state.sequence, (jlong)session,
                                   value, (jlong)state.input_epoch, body);
        (*env)->DeleteLocalRef(env, body);
    } else {
        (*env)->CallVoidMethod(env, self, v->result, (jint)result.request_id, (jint)result.code,
                               (jlong)session, value);
    }
    (*env)->DeleteLocalRef(env, value);
    return (*env)->ExceptionCheck(env) ? -ECANCELED : 0;
}

static int clipboard_set(JNIEnv *env, jobject self, viewer *v, n2t_header h,
                         const uint8_t *data, size_t len)
{
    static const char plain[] = "text/plain", utf8[] = "text/plain;charset=utf-8";
    const n2t_client_info *info = n2t_client_get_info(v->client);
    n2t_clipboard_set m;
    if (!h.target_id || h.flags || len > info->max_payload_len ||
        n2t_decode_clipboard_set(&m, data, len) != (int)len) return -EPROTO;
    // The server forwards workspace SET with the focused producer's surface ID.
    if (info->role != N2T_CLIENT_ROLE_VIEWER || v->read_only || (!v->desktop && h.target_id != v->root))
        return 0;
    if (!(m.mime.len == sizeof plain - 1 && !memcmp(m.mime.data, plain, m.mime.len)) &&
        !(m.mime.len == sizeof utf8 - 1 && !memcmp(m.mime.data, utf8, m.mime.len))) return 0;
    if (!m.data.len || !n2t_valid_text((n2t_string){(const char *)m.data.data, m.data.len})) return 0;
    return send_bytes(env, self, v->clipboard, (jint)h.target_id, m.data.data, m.data.len);
}

static int dispatch(JNIEnv *env, jobject self, viewer *v, n2t_header h,
                    const uint8_t *data, size_t len)
{
    jint id = (jint)h.target_id;
    uint64_t caps = n2t_client_get_info(v->client)->caps;
    if (h.opcode == N2T_OP_MOBILE_STATE || h.opcode == N2T_OP_MOBILE_RESULT)
        return mobile_frame(env, self, v, h, data, len);
    if (h.opcode == N2T_OP_CLIPBOARD_SET)
        return clipboard_set(env, self, v, h, data, len);
    if (h.opcode == N2T_OP_PONG) {
        n2t_pong pong;
        if (id || h.flags || n2t_decode_pong(&pong, data, len) != (int)len) return -EPROTO;
        (*env)->CallVoidMethod(env, self, v->pong, (jlong)pong.nonce);
        return (*env)->ExceptionCheck(env) ? -ECANCELED : 0;
    }
    if (h.opcode == N2T_OP_ERROR) {
        n2t_error error;
        if (id || h.flags || n2t_decode_error(&error, data, len) != (int)len || !n2t_valid_text(error.message))
            return -EPROTO;
        if (v->desktop) {
            if (!error.code && !error.failed_opcode && !error.message.len) return -ECANCELED;
            (*env)->CallVoidMethod(env, self, v->desktop_error, (jint)error.code);
            return (*env)->ExceptionCheck(env) ? -ECANCELED : 0;
        }
        if (error.failed_opcode != N2T_OP_SESSION_ATTACH) return -EPROTO;
        switch (error.code) {
        case -ENOENT:
        case -EACCES:
        case -EBUSY:
            return error.code;
        default:
            return -EPROTO;
        }
    }
    if (v->desktop) {
        switch (h.opcode) {
        case N2T_OP_DESKTOP_SCENE:
            if (id || h.flags) return -EPROTO;
            return send_bytes(env, self, v->scene, id, data, len);
        case N2T_OP_DRAW_LIST:
        case N2T_OP_RASTER_TILE:
        case N2T_OP_CURSOR_PRESENCE:
        case N2T_OP_FRAME_COMMIT: {
            jboolean known = (*env)->CallBooleanMethod(env, self, v->stream, id);
            if ((*env)->ExceptionCheck(env)) return -ECANCELED;
            if (!known) return -EPROTO;
            break;
        }
        default:
            return 0; // Outputs have no direct session or surface controls.
        }
    }
    if (!id) return -EPROTO;
#define DECODE(type) \
    n2t_##type m; \
    if (n2t_decode_##type(&m, data, len) != (int)len) return -EPROTO
    switch (h.opcode) {
    case N2T_OP_SHARE_POLICY: {
        DECODE(share_policy);
        if (h.target_id != v->session || m.read_only > 1 ||
            m.resize_policy > N2T_RESIZE_POLICY_FIXED_SCALED) return -EPROTO;
        v->read_only = m.read_only;
        (*env)->CallVoidMethod(env, self, v->policy, v->read_only);
        break;
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        if (!valid_size(m.width, m.height, m.scale)) return -EPROTO;
        if (!v->root) v->root = h.target_id;
        (*env)->CallVoidMethod(env, self, v->configure, id, (jint)m.width, (jint)m.height,
                               m.scale, h.target_id == v->root);
        break;
    }
    case N2T_OP_SURFACE_TITLE: {
        DECODE(surface_title);
        if (!n2t_valid_text(m.title)) return -EPROTO;
        return send_bytes(env, self, v->title, id, m.title.data, m.title.len);
    }
    case N2T_OP_SURFACE_DESTROY:
        if (len) return -EPROTO;
        if (v->root == h.target_id) v->root = 0;
        (*env)->CallVoidMethod(env, self, v->destroy, id);
        break;
    case N2T_OP_DRAW_LIST: {
        n2t_draw_iter it;
        n2t_draw_command cmd;
        if (!(caps & N2T_CAP_DRAW_LIST) || n2t_draw_iter_init(&it, data, len)) return -EPROTO;
        int rc;
        do {
            rc = n2t_draw_iter_next(&it, &cmd);
        } while (rc > 0);
        if (rc < 0) return rc;
        return send_bytes(env, self, v->draw, id, data, len);
    }
    case N2T_OP_RASTER_TILE: {
        DECODE(raster_tile);
        return raster(env, self, v, h, &m);
    }
    case N2T_OP_COMPOSE_EMBED: {
        DECODE(compose_embed);
        if (!(caps & N2T_CAP_COMPOSE) || !m.child_id || m.child_id == h.target_id ||
            !m.w || !m.h || m.w > INT32_MAX || m.h > INT32_MAX) return -EPROTO;
        return send_bytes(env, self, v->embed, id, data, len);
    }
    case N2T_OP_COMPOSE_REMOVE: {
        DECODE(compose_remove);
        if (!(caps & N2T_CAP_COMPOSE) || !m.child_id || m.child_id == h.target_id) return -EPROTO;
        (*env)->CallVoidMethod(env, self, v->remove, id, (jint)m.child_id);
        break;
    }
    case N2T_OP_FRAME_COMMIT: {
        DECODE(frame_commit);
        (*env)->CallVoidMethod(env, self, v->commit, id);
        if ((*env)->ExceptionCheck(env)) return -ECANCELED;
        return n2t_client_frame_ack(v->client, h.target_id, m.sequence, 2);
    }
    case N2T_OP_CURSOR_PRESENCE:
    case N2T_OP_CLIPBOARD_DATA:
        return 0;
    default:
        return -EPROTO;
    }
#undef DECODE
    return (*env)->ExceptionCheck(env) ? -ECANCELED : 0;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeOpenWake(
    JNIEnv *env, jobject self, jlong handle)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!v || v->wake >= 0) return -EINVAL;
    v->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    return v->wake;
}

JNIEXPORT void JNICALL Java_org_n2t_android_NativeClient_nativeWake(
    JNIEnv *env, jobject self, jint fd)
{
    // The UI holds only the wake fd. A full counter already guarantees a wake.
    while (eventfd_write(fd, 1) < 0 && errno == EINTR) {}
}

static int step(viewer *v, int timeout_ms)
{
    n2t_client *c = v->client;
    // Buffered frames need no new fd edge. Return drained writes to the input queue too.
    bool pending = n2t_client_want_write(c);
    int rc = n2t_client_step(c, 0);
    if (rc || !timeout_ms || (pending && !n2t_client_want_write(c))) return rc;
    struct pollfd fds[] = {
        {v->wake, POLLIN, 0},
        {n2t_client_fd(c), POLLIN, 0},
        {n2t_client_want_write(c) ? n2t_client_write_fd(c) : -1, POLLOUT, 0}
    };
    rc = poll(fds, 3, timeout_ms);
    if (rc < 0) return errno == EINTR ? 0 : -errno;
    if (fds[0].revents) {
        eventfd_t count;
        if (eventfd_read(v->wake, &count) < 0 && errno != EINTR) return -errno;
        return 0;
    }
    return rc ? n2t_client_step(c, 0) : 0;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativePing(
    JNIEnv *env, jobject self, jlong handle, jlong nonce)
{
    viewer *v = (viewer *)(intptr_t)handle;
    return n2t_client_ping(v->client, nonce);
}

static int text_limit(const viewer *v)
{
    // Length-prefixed text, optionally nested inside DESKTOP_INPUT.
    return (int)n2t_client_get_info(v->client)->max_payload_len - (v->desktop ? 26 : 4);
}

static jint step_frames(JNIEnv *env, jobject self, jlong handle, jint timeout_ms, bool probe)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!v || (!v->session && !v->desktop) || v->wake < 0 || timeout_ms < -1) return -EINVAL;
    if (v->caps) {
        const n2t_client_info *info = n2t_client_get_info(v->client);
        bool gestures = info->caps & N2T_CAP_SCROLL_GESTURES;
        (*env)->CallVoidMethod(env, self, v->caps, gestures, text_limit(v));
        if ((*env)->ExceptionCheck(env)) return -ECANCELED;
        v->caps = NULL;
    }
    bool pending = n2t_client_want_write(v->client);
    int rc = step(v, timeout_ms);
    if (rc <= 0) return rc;
    // A readable turn can also finish a blocked write, before dispatch queues frame ACKs.
    if (pending && !n2t_client_want_write(v->client)) {
        (*env)->CallVoidMethod(env, self, v->flushed);
        if ((*env)->ExceptionCheck(env)) return -ECANCELED;
    }
    for (int count = 0; count < STEP_FRAMES; ++count) {
        n2t_header h;
        const uint8_t *data;
        size_t len;
        rc = poll_frame(v, &h, &data, &len);
        if (rc <= 0) return rc < 0 ? rc : count;
#ifndef NDEBUG
        if (probe && h.opcode == N2T_OP_DRAW_LIST) {
            (*env)->CallVoidMethod(env, self, v->probe_receive,
                                   (jlong)n2t_client_received_bytes(v->client));
            if ((*env)->ExceptionCheck(env)) return -ECANCELED;
        }
#endif
        rc = dispatch(env, self, v, h, data, len);
        if (rc < 0) return rc;
        // Finish at least one frame even under continuous input. Buffered
        // frames will be picked up by step() without waiting for a new edge.
        eventfd_t wakes;
        if (!eventfd_read(v->wake, &wakes)) return count + 1;
        if (errno != EAGAIN && errno != EINTR) return -errno;
    }
    return STEP_FRAMES;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeStep(
    JNIEnv *env, jobject self, jlong handle, jint timeout_ms)
{
    return step_frames(env, self, handle, timeout_ms, false);
}

#ifndef NDEBUG
JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeProbeStep(
    JNIEnv *env, jobject self, jlong handle, jint timeout_ms)
{
    return step_frames(env, self, handle, timeout_ms, true);
}
#endif

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeFlush(
    JNIEnv *env, jobject self, jlong handle, jint timeout_ms)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!v || timeout_ms < 0) return -EINVAL;
    return n2t_client_flush(v->client, timeout_ms);
}

static bool writable(const viewer *v)
{
    return v && (v->desktop || (v->root && !v->read_only));
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeMobileCommand(
    JNIEnv *env, jobject self, jlong handle, jint request, jint action, jlong session,
    jstring launch, jbyteArray argument, jint mode)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!v || !v->desktop || !(n2t_client_get_info(v->client)->caps & N2T_CAP_MOBILE_WORKSPACE) ||
        !request || action < 1 || action > 8 || session < 0 || session > UINT32_MAX ||
        !launch || !argument || (unsigned)mode > 1) return -EINVAL;
    jsize n = (*env)->GetStringLength(env, launch);
    if (n != (session ? 32 : 0) || (*env)->GetStringUTFLength(env, launch) != n) return -EINVAL;
    char token[33] = {0};
    (*env)->GetStringUTFRegion(env, launch, 0, n, token);
    if ((*env)->ExceptionCheck(env)) return -EINVAL;
    jsize size = (*env)->GetArrayLength(env, argument);
    if (size > N2T_MOBILE_ARGUMENT_BYTES) return -EMSGSIZE;
    jbyte *bytes = size ? (*env)->GetByteArrayElements(env, argument, NULL) : NULL;
    if (size && !bytes) return -ENOMEM;
    n2t_mobile_command command = {request, action, session, {token, n},
                                  {size ? (const char *)bytes : "", size}, mode};
    int rc = n2t_client_mobile_command(v->client, &command);
    if (bytes) (*env)->ReleaseByteArrayElements(env, argument, bytes, JNI_ABORT);
    return rc;
}

static int desktop_input(viewer *v, jlong revision, jlong epoch, uint16_t kind,
                         const uint8_t *body, int len)
{
    if (kind != N2T_OP_FOCUS_EVENT && (!revision || !epoch)) return -EINVAL;
    if (len < 0) return len;
    n2t_desktop_input input = {revision, epoch, kind, {body, len}};
    return n2t_client_desktop_input(v->client, &input);
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativePointer(
    JNIEnv *env, jobject self, jlong handle, jfloat x, jfloat y, jint button, jint action, jint mods,
    jlong revision, jlong epoch)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!writable(v)) return -EACCES;
    if (!isfinite(x) || !isfinite(y) || (unsigned)button > UINT16_MAX ||
        (unsigned)action > N2T_POINTER_ACTION_LEAVE || (unsigned)mods > 15) return -EINVAL;
    n2t_pointer_event pointer = {x, y, button, action, mods};
    if (v->desktop) {
        if (action == N2T_POINTER_ACTION_PRESS || action == N2T_POINTER_ACTION_RELEASE) {
            if (!button || button > 32) return -EINVAL;
        } else pointer.button = 0;
        uint8_t body[32];
        return desktop_input(v, revision, epoch, N2T_OP_POINTER_EVENT, body,
                             n2t_encode_pointer_event(body, sizeof body, &pointer));
    }
    return n2t_client_send_pointer(v->client, v->root, &pointer);
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeScroll(
    JNIEnv *env, jobject self, jlong handle, jfloat dx, jfloat dy, jint mods, jfloat x, jfloat y,
    jlong revision, jlong epoch)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!writable(v)) return -EACCES;
    if (!isfinite(dx) || !isfinite(dy)) return -EINVAL;
    unsigned flags = mods & ~15u;
    if (flags) {
        if (!(n2t_client_get_info(v->client)->caps & N2T_CAP_SCROLL_GESTURES)) return -ENOTSUP;
        if (flags & N2T_SCROLL_FINGER) {
            if ((flags & ~(N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X | N2T_SCROLL_STOP_Y)) ||
                (!dx && !dy && flags == N2T_SCROLL_FINGER)) return -EINVAL;
        } else if (dx || !(mods & N2T_MODIFIER_CTRL) ||
                   (flags != N2T_SCROLL_PINCH_UPDATE &&
                    (dy || (flags != N2T_SCROLL_PINCH_BEGIN && flags != N2T_SCROLL_PINCH_END))))
            return -EINVAL;
    }
    if (v->desktop) {
        if (!isfinite(x) || !isfinite(y)) return -EINVAL;
        n2t_desktop_scroll scroll = {x, y, dx, dy, mods};
        uint8_t body[32];
        return desktop_input(v, revision, epoch, N2T_OP_SCROLL_EVENT, body,
                             n2t_encode_desktop_scroll(body, sizeof body, &scroll));
    }
    n2t_scroll_event scroll = {dx, dy, mods};
    return n2t_client_send_scroll(v->client, v->root, &scroll);
}

static int send_key(viewer *v, jint hid, jint action, jint mods, jlong revision, jlong epoch)
{
    if (!writable(v)) return -EACCES;
    if (hid <= 0 || (unsigned)action > N2T_KEY_ACTION_REPEAT || (unsigned)mods > 15)
        return -EINVAL;
    n2t_key_event key = {hid, mods, action};
    if (v->desktop) {
        uint8_t body[32];
        return desktop_input(v, revision, epoch, N2T_OP_KEY_EVENT, body,
                             n2t_encode_key_event(body, sizeof body, &key));
    }
    return n2t_client_send_key(v->client, v->root, &key);
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeKey(
    JNIEnv *env, jobject self, jlong handle, jint hid, jint action, jint mods, jlong revision, jlong epoch)
{
    return send_key((viewer *)(intptr_t)handle, hid, action, mods, revision, epoch);
}

static int edit_text(viewer *v, int before, int after, const char *text, int n,
                     jlong revision, jlong epoch)
{
    if (n > text_limit(v)) return -EMSGSIZE;
    n2t_text_input input = {{text, n}};
    if (!n2t_valid_text(input.text)) return -EINVAL;
    uint8_t *body = NULL;
    int len = 0;
    if (v->desktop && n) {
        body = malloc(n + 4);
        if (!body) return -ENOMEM;
        len = n2t_encode_text_input(body, n + 4, &input);
    }
    // Validate and encode the entire replacement before queuing any deletion.
    int rc = len < 0 ? len : 0;
    for (int i = 0; !rc && i < before + after; ++i) {
        int hid = i < before ? 42 : 76;
        rc = send_key(v, hid, N2T_KEY_ACTION_PRESS, 0, revision, epoch);
        if (!rc) rc = send_key(v, hid, N2T_KEY_ACTION_RELEASE, 0, revision, epoch);
    }
    if (!rc && n)
        rc = v->desktop ? desktop_input(v, revision, epoch, N2T_OP_TEXT_INPUT, body, len)
                        : n2t_client_send_text(v->client, v->root, text);
    free(body);
    return rc;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeText(
    JNIEnv *env, jobject self, jlong handle, jbyteArray utf8, jlong revision, jlong epoch,
    jint before, jint after)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!writable(v)) return -EACCES;
    if (!utf8 || (unsigned)before > 64 || (unsigned)after > 64) return -EINVAL;
    jsize n = (*env)->GetArrayLength(env, utf8);
    if (n > text_limit(v)) return -EMSGSIZE;
    char *text = malloc(n + 1);
    if (!text) return -ENOMEM;
    (*env)->GetByteArrayRegion(env, utf8, 0, n, (jbyte *)text);
    text[n] = 0;
    int rc = (*env)->ExceptionCheck(env) ? -EINVAL :
             edit_text(v, before, after, text, n, revision, epoch);
    free(text);
    return rc;
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeFocus(
    JNIEnv *env, jobject self, jlong handle, jboolean focused, jlong revision, jlong epoch)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!writable(v)) return -EACCES;
    if (v->desktop) {
        n2t_focus_event focus = {focused};
        uint8_t body[32];
        return desktop_input(v, revision, epoch, N2T_OP_FOCUS_EVENT, body,
                             n2t_encode_focus_event(body, sizeof body, &focus));
    }
    return n2t_client_send_focus(v->client, v->root, focused);
}

JNIEXPORT jint JNICALL Java_org_n2t_android_NativeClient_nativeResize(
    JNIEnv *env, jobject self, jlong handle, jint width, jint height, jfloat scale)
{
    viewer *v = (viewer *)(intptr_t)handle;
    if (!writable(v)) return -EACCES;
    if (!valid_size(width, height, scale)) return -EINVAL;
    if (v->desktop) {
        n2t_desktop_output_size size = {width, height, scale};
        return n2t_client_desktop_output_size(v->client, &size);
    }
    return n2t_client_send_resize(v->client, v->root, width, height, scale);
}
