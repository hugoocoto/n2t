#ifndef N2T_TRANSPORT_H
#define N2T_TRANSPORT_H

#include <stdint.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/un.h>

#ifdef __cplusplus
extern "C" {
#endif

#define N2T_SOCKET_PATH_CAP sizeof(((struct sockaddr_un *)0)->sun_path)

typedef struct n2t_transport n2t_transport;

enum {
    N2T_TRANSPORT_CAP_STREAM     = 1u << 0,
    N2T_TRANSPORT_CAP_LOCAL      = 1u << 1,
    N2T_TRANSPORT_CAP_FD_PASSING = 1u << 2,
    N2T_TRANSPORT_CAP_ENCRYPTED  = 1u << 3
};

/* Pointer constructors return NULL and set errno. Integer functions return
 * negative errno on failure. Listeners are caller-owned pollable fds.
 * The caller also owns cleanup of the Unix socket pathname. */
int n2t_default_socket_path(char *out, size_t cap);
int n2t_transport_unix_listen(const char *path, int backlog);
n2t_transport *n2t_transport_unix_accept(int listener);
n2t_transport *n2t_transport_unix_connect(const char *path);
n2t_transport *n2t_transport_unix_from_fd(int fd);

/* NULL listen host selects a wildcard address. Name resolution is synchronous.
 * Connect uses the first viable address and may return a pending connection.
 * Poll for POLLOUT and call finish_connect until it returns 0 or a terminal
 * error. Dispose of the transport on a terminal error. */
int n2t_transport_tcp_listen(const char *host, uint16_t port, int backlog);
n2t_transport *n2t_transport_tcp_accept(int listener);
n2t_transport *n2t_transport_tcp_connect(const char *host, uint16_t port);
n2t_transport *n2t_transport_tcp_from_fd(int fd);
int n2t_transport_finish_connect(n2t_transport *t);

int n2t_transport_socketpair(n2t_transport **a, n2t_transport **b);

/* Return 1 for an exact saved Host alias, 0 for ordinary SSH, or negative
 * errno for unsafe or unreadable configuration. Never fall back on error. */
int n2t_ssh_config_for_host(const char *host, char *path, size_t cap);

static inline int n2t_ssh_config_for_destination(const char *destination, char *path, size_t cap)
{
    const char *at = strrchr(destination, '@');
    return n2t_ssh_config_for_host(at ? at + 1 : destination, path, cap);
}

/* Return a validated, caller-owned config fd or negative errno (including
 * -ENOENT when absent). */
int n2t_ssh_open_config(char *path, size_t cap);

#define N2T_SSH_DIGEST_CAP 44 /* Base64url-encoded 256-bit digest and NUL. */
typedef struct {
    char digest[N2T_SSH_DIGEST_CAP]; /* Empty for ordinary SSH. */
    const char *supplied; /* Borrowed picker socket, only for the current policy. */
    char control[N2T_SOCKET_PATH_CAP]; /* Saved ControlPath or "none". */
} n2t_ssh_policy;

/* Same return convention as n2t_ssh_config_for_host. */
int n2t_ssh_policy_for_destination(const char *destination, char *path, size_t cap,
                                   n2t_ssh_policy *policy);

/* from_fd and stdio_open take ownership only on success. They set CLOEXEC
 * and O_NONBLOCK (the latter affects all duplicates). rfd may equal wfd.
 * Only ssh_spawn advertises encryption. remote_cmd is interpreted remotely
 * and must be trusted. The transport exclusively waits for the ssh child
 * on close. Do not reap it elsewhere or enable automatic SIGCHLD reaping
 * while it is owned (required for safe signaling without pidfds). */
n2t_transport *n2t_transport_stdio_open(int rfd, int wfd);
n2t_transport *n2t_transport_ssh_spawn(const char *host, const char *remote_cmd);

/* True only for a Unix descriptor transport with verified peer euid. */
int n2t_transport_same_user(const n2t_transport *t);
unsigned n2t_transport_capabilities(const n2t_transport *t);
/* Borrowed poll descriptors. get_fd is the read descriptor. */
int n2t_transport_get_fd(const n2t_transport *t);
int n2t_transport_get_write_fd(const n2t_transport *t);

/* Short transfers are normal. Would-block returns -EAGAIN. A read of
 * nonzero length returning 0 indicates EOF. */
ssize_t n2t_transport_read(n2t_transport *t, void *buf, size_t len);
ssize_t n2t_transport_write(n2t_transport *t, const void *buf, size_t len);
ssize_t n2t_transport_readv(n2t_transport *t, const struct iovec *iov, int count);
ssize_t n2t_transport_writev(n2t_transport *t, const struct iovec *iov, int count);

/* Each fd travels with one marker byte. At that stream position the receiver
 * must call recv_fd, since ordinary reads discard ancillary data. Success
 * returns 1, EOF returns 0. Sender retains its fd, receiver owns *out. */
int n2t_transport_send_fd(n2t_transport *t, int fd);
int n2t_transport_recv_fd(n2t_transport *t, int *out);

/* Close is idempotent. Destroy also closes and releases the object. */
int n2t_transport_close(n2t_transport *t);
void n2t_transport_destroy(n2t_transport *t);

#ifdef __cplusplus
}
#endif

#endif
