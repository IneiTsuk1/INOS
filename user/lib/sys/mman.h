#pragma once
#include <stddef.h>
#include "sys/types.h"
#include "inos/abi.h"           /* PROT_, MAP_, MS_, MADV_ */

#define MAP_FAILED ((void *)-1)
#define MAP_ANON   MAP_ANONYMOUS

void *mmap(void *address, size_t length, int prot, int flags, int fd, off_t offset);
int munmap(void *address, size_t length);
int mprotect(void *address, size_t length, int prot);
int mlock(const void *address, size_t length);
int munlock(const void *address, size_t length);
int msync(void *address, size_t length, int flags);
int madvise(void *address, size_t length, int advice);

/* Shared memory objects, by name ("/name"): map them with MAP_SHARED, and
   size them with ftruncate. The descriptor has FD_CLOEXEC set. */
int shm_open(const char *name, int flags, mode_t mode);
int shm_unlink(const char *name);
