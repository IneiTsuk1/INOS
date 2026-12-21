#pragma once
#include "sys/types.h"
#include "inos/abi.h"

/* open(path, flags) or open(path, flags | O_CREAT, mode). */
int open(const char *path, int flags, ...);
int creat(const char *path, mode_t mode);
int fcntl(int fd, int command, ...);
