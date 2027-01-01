#ifndef N2T_PLATFORM_INTERNAL_H
#define N2T_PLATFORM_INTERNAL_H

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>

/* The selected backend supplies these operations in place of POSIX defaults. */
#if defined(__linux__) || defined(__FreeBSD__)
#define N2T_HAVE_PIPE2_ACCEPT4 1
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__) || defined(__DragonFly__)
#define N2T_HAVE_GETPEEREID 1
#endif

#ifdef __linux__
#include <sys/syscall.h>
#define N2T_HAVE_LINUX_PROCESS 1
#define N2T_HAVE_UNIX_STREAM_HOOKS 1
/* QEMU can leak host fds when it truncates SCM_RIGHTS for the guest.
 * Fit Linux's SCM_MAX_FD (253) plus SCM_CREDENTIALS and SCM_PIDFD. */
#define N2T_UNIX_CONTROL_SIZE (CMSG_SPACE(253 * sizeof(int)) + \
                               CMSG_SPACE(sizeof(struct ucred)) + CMSG_SPACE(sizeof(int)))
/* SCM_PIDFD Linux UAPI value, also needed with older libc headers. */
#define N2T_SCM_PIDFD 0x04
#define N2T_CATALOG_OPEN_MODE O_PATH
#if defined(__NR_landlock_create_ruleset) && __has_include(<linux/landlock.h>)
#define N2T_HAVE_LANDLOCK 1
#include <linux/landlock.h>
#endif
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
#define N2T_HAVE_CHILD_WATCH 1
int n2t_open_child_watch(int child);
int n2t_signal_child_watch(int fd, int sig);
#endif
#endif

#ifdef __APPLE__
#define N2T_HAVE_EXEC_STAGE 1
/* Keep native field access working for the CLI and timestamp fixtures. */
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec

/* XNU installs all rights before truncating copyout. sockargs bounds
 * the entire control message by MCLBYTES. */
#define N2T_UNIX_CONTROL_SIZE MCLBYTES
#define N2T_URL_OPENER "open"
#else
#define N2T_URL_OPENER "xdg-open"
#define N2T_URL_NEEDS_DISPLAY 1
#endif

#ifdef __OpenBSD__
/* sockargs caps control data at MCLBYTES (2 KiB in sys/mbuf.h).
 * A short buffer makes unp_externalize discard the rights with
 * EMSGSIZE before soreceive consumes the payload. */
#define N2T_UNIX_CONTROL_SIZE 2048
#endif

#ifndef N2T_UNIX_CONTROL_SIZE
#define N2T_UNIX_CONTROL_SIZE CMSG_SPACE(sizeof(int))
#endif

#ifdef __ANDROID__
#define N2T_HAVE_TERMUX 1
#define N2T_HAVE_SSH_RESOLVER 1
#endif

#if defined(__ANDROID__) || defined(__APPLE__)
#define N2T_HAVE_SOCKET_FALLBACK_DIR 1
#define N2T_SHM_USE_TMPFILE 1
const char *n2t_socket_fallback_dir(char *prefix_tmp);
#endif

#ifdef __linux__
#ifdef MFD_CLOEXEC
#define N2T_HAVE_MEMFD 1
#endif
#ifdef F_SEAL_SHRINK
#define N2T_HAVE_SHRINK_SEAL 1
#endif
#if defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE)
#define N2T_SNAPSHOT_SEALS (F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW)
#endif
#endif

int n2t_open_shared_fallback(void);

static inline int n2t_check_buffer_size(size_t size)
{
    if (!size)
        return -EINVAL;
    if (size > PTRDIFF_MAX)
        return -EOVERFLOW;
    off_t length = (off_t)size;
    if (length < 0 || (size_t)length != size)
        return -EOVERFLOW;
    return 0;
}

#endif
