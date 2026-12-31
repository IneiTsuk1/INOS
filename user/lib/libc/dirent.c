/* opendir and readdir, on open(O_DIRECTORY) and getdents. */
#include "libc.h"
#include "sys/syscall.h"

struct DIR {
    int fd;
    size_t used, at;                /* bytes in buffer, and the next record */
    struct dirent entry;
    _Alignas(8) char buffer[2048];
};

DIR *opendir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return NULL;
    DIR *d = malloc(sizeof(*d));
    if (d == NULL) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    d->fd = fd;
    d->used = d->at = 0;
    return d;
}

struct dirent *readdir(DIR *d) {
    if (d->at >= d->used) {
        long n = __syscall_ret(__syscall3(SYS_GETDENTS, d->fd, (long)d->buffer, sizeof(d->buffer)));
        if (n <= 0) return NULL;    /* the end (errno unchanged), or an error */
        d->used = (size_t)n;
        d->at = 0;
    }
    const struct inos_dirent *e = (const struct inos_dirent *)(d->buffer + d->at);
    d->at += e->d_reclen;
    d->entry.d_ino = e->d_ino;
    d->entry.d_type = e->d_type;
    strncpy(d->entry.d_name, e->d_name, sizeof(d->entry.d_name) - 1);
    d->entry.d_name[sizeof(d->entry.d_name) - 1] = '\0';
    return &d->entry;
}

void rewinddir(DIR *d) {
    lseek(d->fd, 0, SEEK_SET);
    d->used = d->at = 0;
}

int closedir(DIR *d) {
    int r = close(d->fd);
    free(d);
    return r;
}

int dirfd(DIR *d) {
    return d->fd;
}
