/* Linux host test in Bash from the repository root with JAVA_HOME set:
   cc -I"$JAVA_HOME/include" -I"$JAVA_HOME/include/linux" -Ilibn2t -Iprotocol -Iplatform \
      android/app/src/test/cpp/transport.c protocol/n2t_proto.c \
      "platform/posix/"*.c "platform/linux/"*.c \
      libn2t/n2t_{client,transport,crypto,frame,ring,compress,draw,ws}.c \
      -lsodium -lzstd -llz4 -lm -pthread -o /tmp/android-transport && /tmp/android-transport
*/
#include "../../main/cpp/n2t_jni.c"
#include "n2t_frame.h"
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <sys/socket.h>

static void *wake(void *arg)
{
    usleep(10000);
    Java_org_n2t_android_NativeClient_nativeWake(NULL, NULL, *(int *)arg);
    return NULL;
}

static jclass get_class(JNIEnv *env, jobject self) { return (jclass)self; }
static jmethodID method(JNIEnv *env, jclass cls, const char *name, const char *signature)
{
    return (jmethodID)name;
}
static jboolean no_exception(JNIEnv *env) { return JNI_FALSE; }
static jboolean stream(JNIEnv *env, jobject self, jmethodID id, ...)
{
    assert(!strcmp((const char *)id, "hasDesktopStream"));
    return JNI_TRUE;
}

static const n2t_string launch = {"0123456789abcdef0123456789abcdef", 32};
static const char snapshot[] =
    "{\"folders\":[],\"sessions\":[{\"id\":9,\"launch\":\"0123456789abcdef0123456789abcdef\","
    "\"name\":\"shell\",\"program\":\"term\",\"persistent\":true,\"viewers\":1,\"writers\":1,\"activity\":0}]}";

static jstring new_string(JNIEnv *env, const char *s) { return (jstring)strdup(s); }
static jsize array_len;
static jbyteArray new_bytes(JNIEnv *env, jsize len)
{
    array_len = len;
    return (jbyteArray)malloc(len);
}
static void set_bytes(JNIEnv *env, jbyteArray array, jsize start, jsize len, const jbyte *data)
{
    assert(!start && len == array_len);
    memcpy(array, data, len);
}
static void delete_ref(JNIEnv *env, jobject ref) { free(ref); }

static int callbacks_seen;
static void callback(JNIEnv *env, jobject self, jmethodID id, ...)
{
    const char *order[] = {"onCapabilities", "onMobileState", "onDesktopScene", "onMobileResult",
                           "onFlushed", "onCommit"};
    const char *name = (const char *)id;
    assert(callbacks_seen < 6 && !strcmp(name, order[callbacks_seen]));
    va_list args;
    va_start(args, id);
    if (!strcmp(name, "onMobileState")) {
        assert(va_arg(args, jlong) == 3);
        assert(va_arg(args, jlong) == 9);
        assert(!strcmp((const char *)va_arg(args, jstring), launch.data));
        assert(va_arg(args, jlong) == 8);
        assert(array_len == sizeof snapshot - 1);
        assert(!memcmp(va_arg(args, jbyteArray), snapshot, sizeof snapshot - 1));
    } else if (!strcmp(name, "onMobileResult")) {
        assert(va_arg(args, jint) == 5);
        assert(va_arg(args, jint) == 0);
        assert(va_arg(args, jlong) == 9);
        assert(!strcmp((const char *)va_arg(args, jstring), launch.data));
    }
    va_end(args);
    callbacks_seen++;
}

static JNIEnv env = &(const struct JNINativeInterface_){
    .GetObjectClass = get_class, .GetMethodID = method, .ExceptionCheck = no_exception,
    .CallBooleanMethod = stream, .CallVoidMethod = callback, .NewStringUTF = new_string,
    .NewByteArray = new_bytes, .SetByteArrayRegion = set_bytes, .DeleteLocalRef = delete_ref
};

static void handshake(viewer *v, int peer, bool desktop, bool read_only)
{
    uint64_t caps = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE |
                    N2T_CAP_REMOTE_REPLAY;
    if (desktop) caps |= N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_MOBILE_WORKSPACE;
    enum n2t_client_role role = desktop && read_only ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, caps,
                         role, 1};
    n2t_frame_writer reply;
    assert(!n2t_frame_writer_init(&reply, 128));
    uint8_t bytes[128];
    int n = n2t_encode_hello_ack(bytes, sizeof bytes, &ack);
    assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_HELLO_ACK, 0, 0, bytes, n));
    n = n2t_encode_capabilities(bytes, sizeof bytes, &(n2t_capabilities){caps, 65536});
    assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_CAPABILITIES, 0, 0, bytes, n));
    assert(write(peer, reply.buf.data, reply.buf.len) == (ssize_t)reply.buf.len);
    n2t_frame_writer_free(&reply);
    Java_org_n2t_android_NativeClient_nativeStart(&env, NULL, (intptr_t)v, true,
                                                 desktop ? (jobject)v : NULL, read_only);
    assert(v->desktop == desktop && n2t_client_get_info(v->client)->role == role);
    n = read(peer, bytes, sizeof bytes);
    n2t_header h;
    n2t_hello hello;
    assert(n > 0 && n2t_decode_header(&h, bytes, n) == N2T_HEADER_SIZE && h.opcode == N2T_OP_HELLO);
    assert(n2t_decode_hello(&hello, bytes + N2T_HEADER_SIZE, n - N2T_HEADER_SIZE) == (int)h.payload_len);
    assert(!!(hello.caps & N2T_CAP_MOBILE_WORKSPACE) == desktop);
    assert(!(hello.caps & N2T_CAP_DESKTOP_ACTIONS));
}

static void workspace(viewer *v, int peer)
{
    assert(send_key(v, 42, 1, 0, 7, 8) == -ESTALE);
    n2t_mobile_command select = {5, N2T_MOBILE_ACTION_SELECT, 9, launch, {0}, 0};
    assert(!n2t_client_mobile_command(v->client, &select));
    assert(!n2t_client_flush(v->client, 0));
    uint8_t bytes[512];
    assert(read(peer, bytes, sizeof bytes) > 0);

    n2t_mobile_state state = {3, 9, launch, 8, {snapshot, sizeof snapshot - 1}};
    n2t_desktop_scene scene = {.revision = 7, .input_epoch = 8, .width = 800, .height = 600, .scale = 1};
    n2t_mobile_result result = {5, 0, 9, launch};
    n2t_frame_writer frames;
    assert(!n2t_frame_writer_init(&frames, sizeof bytes));
    int n = n2t_encode_mobile_state(bytes, sizeof bytes, &state);
    assert(n > 0 && !n2t_frame_writer_append(&frames, N2T_OP_MOBILE_STATE, 0, 0, bytes, n));
    n = n2t_encode_desktop_scene(bytes, sizeof bytes, &scene);
    assert(n > 0 && !n2t_frame_writer_append(&frames, N2T_OP_DESKTOP_SCENE, 0, 0, bytes, n));
    n = n2t_encode_mobile_result(bytes, sizeof bytes, &result);
    assert(n > 0 && !n2t_frame_writer_append(&frames, N2T_OP_MOBILE_RESULT, 0, 0, bytes, n));
    assert(write(peer, frames.buf.data, frames.buf.len) == (ssize_t)frames.buf.len);
    n2t_frame_writer_free(&frames);
    // A pending UI wake yields after one complete frame. The rest need no new socket activity.
    Java_org_n2t_android_NativeClient_nativeWake(NULL, NULL, v->wake);
    assert(Java_org_n2t_android_NativeClient_nativeStep(&env, (jobject)v, (intptr_t)v, -1) == 1);
    assert(callbacks_seen == 2);
    assert(Java_org_n2t_android_NativeClient_nativeStep(&env, (jobject)v, (intptr_t)v, -1) == 2);
    assert(callbacks_seen == 4);
}

static void edit(viewer *v, int peer)
{
    char text[65536 - 26];
    static const char tail[] = "\xe7\x8c\xab\r\nnext";
    assert(text_limit(v) == (int)sizeof text);
    assert(edit_text(v, 1, 1, "", text_limit(v) + 1, 7, 8) == -EMSGSIZE);
    assert(edit_text(v, 1, 1, "\xff", 1, 7, 8) == -EINVAL);
    assert(!n2t_client_want_write(v->client));
    for (size_t i = 0; i < sizeof text; ++i)
        text[i] = '!' + i % 90;
    int sndbuf = 4096;
    assert(!setsockopt(n2t_client_write_fd(v->client), SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf));
    assert(!edit_text(v, 1, 1, text, sizeof text, 7, 8));
    jlong handle = (intptr_t)v;
    int rc = Java_org_n2t_android_NativeClient_nativeFlush(NULL, NULL, handle, 0);
    assert(rc == -EAGAIN && n2t_client_want_write(v->client));
    assert(!edit_text(v, 0, 0, tail, sizeof tail - 1, 7, 8));

    n2t_frame_reader reader;
    assert(!n2t_frame_reader_init(&reader, sizeof text + 512));
    uint8_t bytes[4096];
    for (;;) {
        ssize_t n = recv(peer, bytes, sizeof bytes, MSG_DONTWAIT);
        assert(n > 0);
        do {
            assert(!n2t_frame_reader_feed(&reader, bytes, n));
        } while ((n = recv(peer, bytes, sizeof bytes, MSG_DONTWAIT)) > 0);
        assert(n == -1 && errno == EAGAIN);
        if (!rc) break;
        rc = Java_org_n2t_android_NativeClient_nativeFlush(NULL, NULL, handle, 0);
        assert(!rc || rc == -EAGAIN);
    }
    assert(!n2t_client_want_write(v->client));
    for (int i = 0; i < 6; ++i) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        assert(n2t_frame_reader_pop(&reader, &h, &p, &len) == 1 && h.opcode == N2T_OP_DESKTOP_INPUT);
        n2t_desktop_input m;
        assert(n2t_decode_desktop_input(&m, p, len) == (int)len);
        assert(m.revision == 7 && m.input_epoch == 8);
        if (i < 4) {
            n2t_key_event k;
            assert(m.kind == N2T_OP_KEY_EVENT);
            assert(n2t_decode_key_event(&k, m.body.data, m.body.len) == (int)m.body.len);
            assert(k.hid_usage == (i < 2 ? 42u : 76u) && k.action == !(i % 2) && !k.modifiers);
        } else {
            n2t_text_input t;
            assert(m.kind == N2T_OP_TEXT_INPUT);
            assert(n2t_decode_text_input(&t, m.body.data, m.body.len) == (int)m.body.len);
            const char *expected = i == 4 ? text : tail;
            size_t expected_len = i == 4 ? sizeof text : sizeof tail - 1;
            assert(t.text.len == expected_len && !memcmp(t.text.data, expected, expected_len));
        }
    }
    assert(!reader.buf.len);
    n2t_frame_reader_free(&reader);
}

int main(void)
{
    alarm(5);
    int pair[2];
    for (int desktop = 0; desktop <= 1; desktop++) {
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        viewer client = {.client = n2t_client_from_transport(n2t_transport_stdio_open(pair[0], pair[0]))};
        assert(client.client);
        handshake(&client, pair[1], desktop, true);
        if (desktop) {
            assert(!Java_org_n2t_android_NativeClient_nativeFocus(NULL, NULL, (intptr_t)&client, true, 0, 0));
            assert(send_key(&client, 42, 1, 0, 0, 0) == -EINVAL);
        }
        close(pair[1]);
        n2t_client_destroy(client.client);
    }
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    viewer v = {.wake = -1};
    v.client = n2t_client_from_transport(n2t_transport_stdio_open(pair[0], pair[0]));
    assert(v.client);
    assert(Java_org_n2t_android_NativeClient_nativeOpenWake(NULL, NULL, (intptr_t)&v) >= 0);
    handshake(&v, pair[1], true, false);
    workspace(&v, pair[1]);
    edit(&v, pair[1]);

    // Two replies in one read must not require a second readiness notification.
    n2t_frame_writer frames;
    assert(!n2t_frame_writer_init(&frames, 128));
    for (int i = 0; i < 2; ++i)
        assert(!n2t_frame_writer_append(&frames, N2T_OP_PONG, 0, 0, (uint8_t[8]){1}, 8));
    assert(write(pair[1], frames.buf.data, frames.buf.len) == (ssize_t)frames.buf.len);
    n2t_frame_writer_free(&frames);
    for (int i = 0; i < 2; ++i) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        assert(step(&v, -1) == 1 && poll_frame(&v, &h, &p, &len) == 1);
        assert(h.opcode == N2T_OP_PONG && len == 8);
    }

    // A stalled writer must still respond to a UI wake and resume without new input.
    char data[4096] = {0};
    ssize_t queued = 0, n;
    while ((n = write(pair[0], data, sizeof data)) > 0) queued += n;
    assert(errno == EAGAIN && queued > 0);
    assert(!n2t_client_ping(v.client, 7) && n2t_client_flush(v.client, 0) == -EAGAIN);
    pthread_t ui;
    assert(!pthread_create(&ui, NULL, wake, &v.wake));
    assert(!step(&v, -1) && n2t_client_want_write(v.client));
    assert(!pthread_join(ui, NULL));
    struct pollfd wakefd = {v.wake, POLLIN, 0};
    assert(!poll(&wakefd, 1, 0));
    while (queued) {
        n = read(pair[1], data, sizeof data);
        assert(n > 0);
        queued -= n;
    }
    assert(!step(&v, -1) && !n2t_client_want_write(v.client));

    // The turn draining the next ping also delivers a commit and queues its ACK.
    assert(!n2t_client_ping(v.client, 8));
    assert(!n2t_frame_writer_init(&frames, 128));
    assert(!n2t_frame_writer_append(&frames, N2T_OP_FRAME_COMMIT, N2T_FLAG_END_OF_FRAME, 1,
                                    (uint8_t[8]){1}, 8));
    assert(write(pair[1], frames.buf.data, frames.buf.len) == (ssize_t)frames.buf.len);
    n2t_frame_writer_free(&frames);
    assert(Java_org_n2t_android_NativeClient_nativeStep(&env, (jobject)&v, (intptr_t)&v, -1) == 1);
    assert(callbacks_seen == 6 && n2t_client_want_write(v.client));
    close(v.wake);
    close(pair[1]);
    n2t_client_destroy(v.client);
}
