#ifndef N2T_PLATFORM_H
#define N2T_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* For a connected Unix socket, return 0 and store the peer's effective UID
 * in *uid. On failure return negative errno and leave *uid unchanged.
 * Unsupported platforms return -ENOTSUP. Supported platforms reject NULL
 * uid with -EINVAL. Callers must deny access on error. */
int n2t_plat_peer_uid(int fd, uint64_t *uid);

/* As above for the positive peer PID. Check the UID separately.
 * Only backends without PID support return -ENOTSUP. */
int n2t_plat_peer_pid(int fd, int64_t *pid);

/* Mark all descriptors >= first close-on-exec. Return 0 or negative errno. */
int n2t_plat_prepare_exec_fds(int first);

/* Stage before fork, borrowing the verified fd. Darwin also needs its
 * secured directory and basename for a protected same-volume sibling.
 * Elsewhere dirfd/name may be -1/NULL and success stores NULL. Return
 * 0 or negative errno. Release the stage after the child exits. */
struct n2t_exec_stage;
int n2t_plat_stage_verified_file(int fd, int dirfd, const char *name,
                                 struct n2t_exec_stage **out);
void n2t_plat_release_exec_stage(struct n2t_exec_stage *stage); /* NULL is safe. */

/* Replace the process image or return -1 with errno set. Only script
 * callers may permit a verified fd to survive exec for an interpreter. */
int n2t_plat_exec_verified_file(int fd, const struct n2t_exec_stage *stage,
                                bool allow_script, char *const argv[], char *const envp[]);

/* Return a NUL-terminated native executable path on success (0), or
 * negative errno. The caller handles canonicalization and fallback. */
int n2t_plat_self_executable(char *out, size_t cap);

/* Bind to the captured parent or become a child subreaper, respectively.
 * Return 0 or negative errno (-ENOTSUP without platform support). */
int n2t_plat_bind_child_lifetime(int64_t parent);
int n2t_plat_adopt_descendants(void);

/* Atomically exchange both names. Return 0 or negative errno (-ENOSYS
 * without support). The caller owns the displaced file on success. */
int n2t_plat_exchange_files(const char *a, const char *b);

/* Format a NUL-terminated report label. Return 0 or negative errno. */
int n2t_plat_os_description(const char *sysname, char *out, size_t cap);

/* NULL queries desktop eligibility only. Otherwise launch the system
 * opener with one URL and wait for it. Return 0 or negative errno. */
int n2t_plat_open_url(const char *url);

/* Borrow the traversal root for an absolute path. Only the Termux files
 * root with matching credentials may allow group writes. */
const char *n2t_plat_catalog_traversal_root(const char *path);
unsigned n2t_plat_catalog_forbidden_mode(bool traversal_root, uint64_t uid, uint64_t gid);

/* Open a single candidate without following symlinks. Return a caller-owned
 * close-on-exec fd or -1 with errno set. Validate its stat before access. */
int n2t_plat_open_catalog_entry(int dirfd, const char *name);

/* Check execution or obtain read access to that object. Return 0 or negative
 * errno. Only a successful read upgrade replaces *fd and closes the old fd. */
int n2t_plat_catalog_entry_access(int dirfd, const char *name, bool executable, int *fd);

/* Return 0 with a NUL-terminated path, -EINVAL for NULL out or -ENAMETOOLONG
 * if it does not fit both cap and native sun_path. Discard partial output. */
int n2t_plat_default_socket_path(char *out, size_t cap);

/* Resolve ssh before applying control policy. Return 0 with an empty path
 * for PATH search at spawn, or an executable path on Android. Return -EINVAL
 * for NULL path or zero cap, -ENOENT if no executable on Android's PATH
 * fits in cap. Only use path on success. */
int n2t_plat_resolve_ssh(char *path, size_t cap);

/* An empty path searches PATH for argv[0]. The caller owns both pipes (all
 * fds above stderr). The child maps in[0] and out[1] to stdin and stdout
 * and closes all four originals. Store the PID only on success (0), or
 * return negative errno (-EINVAL for a NULL argument or argv[0]). The caller
 * must exclusively wait for this child. */
int n2t_plat_spawn_ssh(const char *path, char *const argv[], const int in[2],
                       const int out[2], int64_t *child);

/* Return a caller-owned close-on-exec fd readable on exit or -1 with errno
 * set (ENOTSUP without build support, otherwise the native error, e.g.
 * ENOSYS or ESRCH). Both child APIs reject PIDs outside [1, INT_MAX] or
 * unrepresentable as pid_t with EINVAL. */
int n2t_plat_watch_child(int64_t child);

/* Return 0 or -1 with errno set. Pass the child's borrowed watch fd or -1.
 * Without a watch, exclusive wait ownership keeps the PID from being reused.
 * Never enable automatic reaping while owning the child. The kill fallback
 * rejects SIG_IGN and SA_NOCLDWAIT with ENOTSUP. */
int n2t_plat_signal_child(int64_t child, int watch_fd, int sig);

/* Make the calling process non-dumpable. Return 0 or negative errno
 * (-ENOTSUP on BSD/Darwin, where callers can use RLIMIT_CORE). */
int n2t_plat_disable_core_dumps(void);

/* Copy the /proc cwd link or comm (without its final newline) as a NUL-
 * terminated string. Return 0 or negative errno, leaving out unchanged on
 * failure. Linux rejects NULL out or pid outside [1, INT_MAX] with -EINVAL
 * and insufficient space with -ERANGE. BSD/Darwin return -ENOTSUP. */
int n2t_plat_process_cwd(int64_t pid, char *out, size_t cap);
int n2t_plat_process_name(int64_t pid, char *out, size_t cap);

/* Disable Linux SO_PASSPIDFD. Return 0 on success or if unsupported,
 * otherwise -1 with errno set. */
int n2t_plat_prepare_unix_stream(int fd);

/* Read once, returning a byte count, 0 at EOF or negative errno (including
 * -EINTR). Reported truncation or unexpected control data yields -EPROTO.
 * Any received descriptors are closed. */
ptrdiff_t n2t_plat_read_unix_bytes(int fd, void *buf, size_t len);

/* Receive a zero marker and one close-on-exec descriptor on a Unix stream.
 * Return 1 and store it in *out, or leave *out unchanged and return 0 at
 * EOF or negative errno. Retry EINTR and report would-block as -EAGAIN.
 * Return -EINVAL for NULL out, -EPROTOTYPE for the wrong socket type,
 * -EPROTO for a bad marker or missing fd and -EMSGSIZE for truncation
 * or extra fds. Close all rejected descriptors. */
int n2t_plat_receive_unix_fd(int fd, int *out);

/* Read one nonblocking stream fragment, returning bytes, 0 at EOF or
 * negative errno. Pass a fresh -1 in *out per call. Store one close-on-exec
 * fd if present, otherwise leave *out unchanged. Close all rejected rights.
 * The caller enforces the descriptor limit across fragments. */
ptrdiff_t n2t_plat_receive_unix_fragment(int fd, void *buf, size_t len, int *out);

/* Write once from a native struct iovec array or send a native struct msghdr.
 * Suppress a newly generated SIGPIPE and preserve a pending one. Return the
 * byte count (possibly short) or -1 with errno set, including EPIPE. */
ptrdiff_t n2t_plat_write_no_sigpipe(int fd, const void *iov, int count);
ptrdiff_t n2t_plat_sendmsg_no_sigpipe(int fd, const void *msg);

/* Return a caller-owned close-on-exec fd for an empty read/write buffer or
 * -1 with errno set. The temporary buffer name is a diagnostic label.
 * A shared buffer may lack shrink protection even on success. */
int n2t_plat_open_temporary_buffer(const char *name);
int n2t_plat_open_shared_buffer(void);

/* Return 0 with caller-owned close-on-exec read and write ends in pair,
 * both nonblocking if requested. On failure return -1 with errno set
 * and no descriptors to close. */
int n2t_plat_open_pipe(int pair[2], bool nonblock);

/* Return a caller-owned close-on-exec socket, nonblocking if requested,
 * or -1 with errno set. The listener remains owned by the caller. */
int n2t_plat_accept_connection(int listener, bool nonblock);

/* Copy the modification or status-change time from a non-NULL stat snapshot.
 * Preserve seconds and nanoseconds without querying the filesystem again. */
struct stat;
struct timespec n2t_plat_file_mtime(const struct stat *st);
struct timespec n2t_plat_file_ctime(const struct stat *st);

/* Stack Landlock filesystem and network restrictions on the helper. Pass
 * a negative file for no read exception or a borrowed regular-file fd to
 * allow reopening that file for reading. For a prompt, pass (-1, true) to
 * leave file reads unrestricted until a subsequent, stricter call.
 * Return 0 on success or if unavailable (missing build support or an ABI
 * probe reporting ENOSYS or EOPNOTSUPP). When available, reject a non-regular
 * file with -EINVAL or a closed fd with -EBADF. Other failures return negative
 * errno. Restrictions already applied remain in force. */
int n2t_plat_restrict_helper_access(int file, bool prompt);

/* Return 0 if the borrowed fd is now or was already sealed against shrink,
 * -ENOTSUP without seal support or another negative errno on failure.
 * Require success before mapping an untrusted buffer. */
int n2t_plat_prevent_buffer_shrink(int fd);

/* Map the first size bytes shared, readable and optionally writable. Return
 * 0, set FD_CLOEXEC and transfer fd to the unused *out on success. Release
 * both with n2t_shm_destroy. On failure leave *out and ownership unchanged
 * and return negative errno (-EINVAL for NULL out, zero size, non-regular or
 * undersized file, -EOVERFLOW if size exceeds PTRDIFF_MAX or cannot fit in off_t). */
struct n2t_shm;
int n2t_plat_map_shared_buffer(int fd, size_t size, bool writable, struct n2t_shm *out);

/* Make shared mapping writes visible to pread on a borrowed fd.
 * Call for each validated range before reading. Return 0 or negative errno. */
int n2t_plat_prepare_shared_read(int fd, uint64_t offset, uint64_t span);

/* Return true if the build headers enable sealed SHM snapshots, false otherwise.
 * The running kernel may still reject snapshot creation or sealing. */
bool n2t_plat_can_seal_snapshot(void);

/* All three return -ENOTSUP without build support, otherwise negative errno
 * on failure. Create returns a caller-owned close-on-exec fd of the requested
 * size, initially zero-filled (-EINVAL for zero, -EOVERFLOW if size exceeds
 * PTRDIFF_MAX or cannot fit in off_t).
 * Seal and check borrow fd and return 0 on success. Check returns -EPERM for
 * missing write, growth or shrink seals, then -EINVAL for a non-regular file
 * or a size mismatch. */
int n2t_plat_create_snapshot(size_t size);
int n2t_plat_seal_snapshot(int fd);
int n2t_plat_is_sealed_snapshot(int fd, size_t size);

/* Store the first child's resolved cwd and return 0 if it leads its session.
 * Otherwise leave dir unchanged and return negative errno (-ENOENT for no
 * child or a non-leader, -ERANGE for insufficient space, -ENOTSUP off Linux).
 * On Linux, return -EINVAL if parent_pid is outside [1, INT_MAX] or dir is NULL. */
int n2t_plat_child_session_cwd(int64_t parent_pid, char *dir, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
