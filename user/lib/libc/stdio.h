/* Buffered files (FILE) and formatted output (stdio.c, printf.c).

   printf formats %d %i %u %x %X %o %c %s %p %% and the floating-point
   %f %F %e %E %g %G %a %A, with the flags - 0 + space #, a width and a
   precision (also as *), and the sizes hh h l ll z j t L.

   stdout and stderr start unbuffered, as inos's printf always was: each
   printf is one write, so what forked children and write() print never
   comes out twice or out of order. setvbuf turns buffering on, as the
   tools do when their output is not a terminal; exit flushes it.
   Files from fopen are fully buffered. */
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"               /* SEEK_SET, SEEK_CUR, SEEK_END */

typedef struct __file FILE;
typedef off_t fpos_t;

extern FILE *stdin, *stdout, *stderr;

#define EOF (-1)
#define BUFSIZ 4096
#define _IOFBF 0                    /* write when the buffer is full */
#define _IOLBF 1                    /* and at each newline           */
#define _IONBF 2                    /* each call at once             */
#define FILENAME_MAX 256
#define FOPEN_MAX 64
#define L_tmpnam 32
#define TMP_MAX 1000000
#define P_tmpdir "/tmp"

FILE *fopen(const char *path, const char *mode);
FILE *fdopen(int fd, const char *mode);
FILE *freopen(const char *path, const char *mode, FILE *f);
int fclose(FILE *f);
int fflush(FILE *f);                /* NULL: every stream */
int setvbuf(FILE *f, char *buffer, int mode, size_t size);
void setbuf(FILE *f, char *buffer);
int fileno(FILE *f);

size_t fread(void *to, size_t size, size_t count, FILE *f);
size_t fwrite(const void *from, size_t size, size_t count, FILE *f);
int fgetc(FILE *f);
int getc(FILE *f);
int getchar(void);
int ungetc(int c, FILE *f);
char *fgets(char *line, int size, FILE *f);
ssize_t getline(char **line, size_t *size, FILE *f);
ssize_t getdelim(char **line, size_t *size, int delimiter, FILE *f);
int fputc(int c, FILE *f);
int putc(int c, FILE *f);
int putchar(int c);
int fputs(const char *s, FILE *f);
int puts(const char *s);            /* s and a newline, to standard output */

int fseek(FILE *f, long offset, int whence);
int fseeko(FILE *f, off_t offset, int whence);
long ftell(FILE *f);
off_t ftello(FILE *f);
void rewind(FILE *f);
int fgetpos(FILE *f, fpos_t *position);
int fsetpos(FILE *f, const fpos_t *position);
int feof(FILE *f);
int ferror(FILE *f);
void clearerr(FILE *f);

int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int fprintf(FILE *f, const char *format, ...) __attribute__((format(printf, 2, 3)));
int dprintf(int file, const char *format, ...) __attribute__((format(printf, 2, 3)));
int sprintf(char *out, const char *format, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *out, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
int asprintf(char **out, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vprintf(const char *format, va_list args);
int vfprintf(FILE *f, const char *format, va_list args);
int vdprintf(int file, const char *format, va_list args);
int vsprintf(char *out, const char *format, va_list args);
int vsnprintf(char *out, size_t size, const char *format, va_list args);
int vasprintf(char **out, const char *format, va_list args);

/* %d %i %u %x %o %c %s %[...] %n %f %e %g and %%, with widths, * and the
   sizes of printf (scanf.c). */
int sscanf(const char *text, const char *format, ...) __attribute__((format(scanf, 2, 3)));
int vsscanf(const char *text, const char *format, va_list args);
int fscanf(FILE *f, const char *format, ...) __attribute__((format(scanf, 2, 3)));
int scanf(const char *format, ...) __attribute__((format(scanf, 1, 2)));

int remove(const char *path);
int rename(const char *from, const char *to);
FILE *tmpfile(void);                /* removed when closed */
char *tmpnam(char *name);
/* Run `command` with /bin/sh -c, reading ("r") or writing ("w") through
   a pipe to it; pclose waits for it and gives its wait status. */
FILE *popen(const char *command, const char *mode);
int pclose(FILE *f);
void perror(const char *prefix);

/* POSIX: the same calls without taking the stream's lock (the caller
   holds it, with flockfile), and the lock itself. */
int getc_unlocked(FILE *f);
int getchar_unlocked(void);
int putc_unlocked(int c, FILE *f);
int putchar_unlocked(int c);
void flockfile(FILE *f);
void funlockfile(FILE *f);
int ftrylockfile(FILE *f);
