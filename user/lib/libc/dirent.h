/* Reading directories: opendir, readdir, closedir (on getdents). */
#pragma once
#include "sys/types.h"
#include "inos/abi.h"           /* DT_ types */

struct dirent {
    ino_t d_ino;
    unsigned char d_type;
    char d_name[256];
};

typedef struct DIR DIR;
DIR *opendir(const char *path);
struct dirent *readdir(DIR *dir);
void rewinddir(DIR *dir);
int closedir(DIR *dir);
int dirfd(DIR *dir);
