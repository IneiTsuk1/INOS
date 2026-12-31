/* The inside of a FILE: for stdio.c, printf.c and scanf.c only. */
#pragma once
#include "stdio.h"
#include "pthread.h"

#define FILE_READ    1u
#define FILE_WRITE   2u
#define FILE_EOF     4u
#define FILE_ERROR   8u
#define FILE_OWN_BUFFER 16u         /* we malloc'd the buffer: free it   */
#define FILE_STATIC  32u            /* stdin, stdout, stderr: not freed  */

struct __file {
    int fd;
    unsigned flags;
    int mode;                       /* _IOFBF, _IOLBF or _IONBF          */
    char *buffer;                   /* NULL until the first use          */
    size_t size;                    /* 0: BUFSIZ when it is made         */
    size_t read_pos, read_end;      /* unread input: buffer[pos, end)    */
    size_t write_used;              /* output not yet written: buffer[0, used) */
    int ungot;                      /* a character from ungetc, or -1    */
    pid_t pid;                      /* popen's child, or 0               */
    char *remove_path;              /* tmpfile: removed on fclose        */
    pthread_mutex_t lock;           /* taken through __stdio_lock: recursive */
    pthread_t owner;                /* the thread holding it, or NULL */
    int depth;                      /* how many times it holds it */
    struct __file *next;            /* every open stream, for fflush(NULL) */
    char one[1];                    /* the buffer of an unbuffered stream */
};

/* Not for programs: libinos.so keeps these names to itself. */
#pragma GCC visibility push(hidden)
void __stdio_lock(FILE *f);
void __stdio_unlock(FILE *f);
/* With the lock held: write n bytes through the buffer. Returns how many. */
size_t __stdio_write(FILE *f, const char *data, size_t n);
/* With the lock held: the next byte, or EOF. */
int __stdio_getc(FILE *f);
#pragma GCC visibility pop
