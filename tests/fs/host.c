/* fstool's main program, and the host's side of fstool.h. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "fstool.h"

/* fstool_main: what is on the other side has this prefix (mk/checks.mk, link_unit). */
int inos_fstool_main(int argc, char **argv, uint8_t *disk, uint64_t bytes);

static const char *file;
static uint64_t size;

void *host_malloc(size_t bytes) { return malloc(bytes); }
void host_free(void *p) { free(p); }
void host_vprint(const char *format, va_list args) { vprintf(format, args); }
uint32_t host_now(void) { return (uint32_t)time(NULL); }

double host_seconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

void host_die(const char *why) {
    fflush(stdout);
    fprintf(stderr, "fstool: %s: %s\n", file ? file : "", why);
    exit(3);
}

char *host_line(void) {
    static char *line;
    static size_t room;
    ssize_t n = getline(&line, &room, stdin);
    if (n < 0) {
        free(line);
        line = NULL;
        return NULL;
    }
    if (n > 0 && line[n - 1] == '\n') line[n - 1] = '\0';
    return line;
}

void host_save(const uint8_t *disk) {
    int fd = open(file, O_WRONLY);
    for (uint64_t done = 0; done < size; ) {
        ssize_t n = write(fd, disk + done, size - done);
        if (n <= 0) host_die("cannot write the image back");
        done += (uint64_t)n;
    }
    close(fd);
}

uint8_t *host_file(const char *path, size_t *bytes) {
    struct stat st;
    int fd = open(path, O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0) host_die("cannot open that file");
    *bytes = (size_t)st.st_size;
    uint8_t *data = mmap(NULL, *bytes ? *bytes : 1, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) host_die("cannot map that file");
    close(fd);
    return data;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: fstool IMAGE probe | dump | read SEED | change BLOB | damage SEED ROUNDS [FIRST-ROUND]\n");
        return 2;
    }
    file = argv[1];
    size_t bytes;
    uint8_t *disk = host_file(file, &bytes);
    size = bytes;
    int result = inos_fstool_main(argc - 2, argv + 2, disk, size);
    munmap(disk, bytes);
    return result;
}
