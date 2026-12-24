#pragma once
#include "inos/abi.h"           /* struct statvfs, ST_RDONLY */
int statvfs(const char *path, struct statvfs *out);
