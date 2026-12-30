/* Between the kernel's file systems, built for this computer (fstool.c), and the
   program around them (host.c). Neither sees the other's headers. */
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

/* fstool.c: 0 if all went well. `disk` is a copy that may be changed. */
int fstool_main(int argc, char **argv, uint8_t *disk, uint64_t bytes);

/* host.c */
void *host_malloc(size_t size);
void host_free(void *p);
void host_vprint(const char *format, va_list args);
char *host_line(void);                          /* the next line of the input, without its end; NULL: no more */
void host_save(const uint8_t *disk);            /* the disk goes back into the file it came from */
uint8_t *host_file(const char *path, size_t *size);
uint32_t host_now(void);
_Noreturn void host_die(const char *why);
double host_seconds(void);
