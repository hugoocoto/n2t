#define _GNU_SOURCE
#include "n2t_platform.h"
#include "platform_internal.h"
#include "n2t_fd_internal.h"
#include "n2t_shm.h"

#include <stdio.h>
#include <unistd.h>

/* The browser viewer also checks font timestamps and links only this backend file. */
struct timespec n2t_plat_file_mtime(const struct stat *st)
{
    return st->st_mtim;
}

struct timespec n2t_plat_file_ctime(const struct stat *st)
{
    return st->st_ctim;
}

#if !defined(N2T_HAVE_MEMFD) || defined(N2T_SHM_USE_TMPFILE)
static int open_tmpfile(void)
{
    FILE *file = tmpfile();
    if (!file)
        return -1;
    int fd = fcntl(fileno(file), F_DUPFD_CLOEXEC, 3);
    int saved = errno;
    fclose(file);
    errno = saved;
    return fd;
}
#endif

#ifndef N2T_HAVE_MEMFD
int n2t_plat_open_temporary_buffer(const char *name)
{
    (void)name;
    return open_tmpfile();
}

int n2t_plat_open_shared_buffer(void)
{
    return n2t_open_shared_fallback();
}
#endif

int n2t_open_shared_fallback(void)
{
#ifdef N2T_SHM_USE_TMPFILE
    /* The scene reads damage with pread, which needs a regular file on Darwin. */
    return open_tmpfile();
#else
    /* O_EXCL handles concurrent creators, including threads in this process. */
    for (unsigned i = 0; i < 128; ++i) {
        char name[25];
        snprintf(name, sizeof name, "/n2t-%u-%u", (unsigned)getpid(), i);
        int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0) {
            if (errno == EEXIST)
                continue;
            return -1;
        }
        if (shm_unlink(name) == 0)
            return fd;
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    errno = EEXIST;
    return -1;
#endif
}

int n2t_plat_map_shared_buffer(int fd, size_t size, bool writable, n2t_shm *out)
{
    if (!out)
        return -EINVAL;
    int rc = n2t_check_buffer_size(size);
    if (rc < 0)
        return rc;
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -errno;
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)size)
        return -EINVAL;
    int prot = PROT_READ | (writable ? PROT_WRITE : 0);
    void *data = mmap(NULL, size, prot, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED)
        return -errno;
    if (n2t_configure_fd(fd, 0) < 0) {
        rc = -errno;
        munmap(data, size);
        return rc;
    }
    *out = (n2t_shm){ .fd = fd, .data = data, .size = size };
    return 0;
}

int n2t_plat_prepare_shared_read(int fd, uint64_t offset, uint64_t span)
{
#ifdef __OpenBSD__
    /* Flush shared vnode pages before pread. PROT_NONE prevents accidental
     * access if the peer truncates the file. */
    size_t prefix = offset % getpagesize();
    if (span > PTRDIFF_MAX - prefix || offset > INT64_MAX - span)
        return -EOVERFLOW;
    size_t length = prefix + (size_t)span;
    void *map = mmap(NULL, length, PROT_NONE, MAP_SHARED, fd, (off_t)(offset - prefix));
    if (map == MAP_FAILED)
        return -errno;
    int rc = msync(map, length, MS_SYNC) < 0 ? -errno : 0;
    if (munmap(map, length) < 0 && !rc)
        rc = -errno;
    return rc;
#else
    (void)fd;
    (void)offset;
    (void)span;
    return 0;
#endif
}

#ifndef N2T_HAVE_SHRINK_SEAL
int n2t_plat_prevent_buffer_shrink(int fd)
{
    (void)fd;
    return -ENOTSUP;
}
#endif

bool n2t_plat_can_seal_snapshot(void)
{
#ifdef N2T_SNAPSHOT_SEALS
    return true;
#else
    return false;
#endif
}

#ifndef N2T_SNAPSHOT_SEALS
int n2t_plat_create_snapshot(size_t size)
{
    (void)size;
    return -ENOTSUP;
}

int n2t_plat_seal_snapshot(int fd)
{
    (void)fd;
    return -ENOTSUP;
}

int n2t_plat_is_sealed_snapshot(int fd, size_t size)
{
    (void)fd;
    (void)size;
    return -ENOTSUP;
}
#endif
