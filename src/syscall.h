#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "idt.h"

/* System call numbers: a user program puts one in rax before the syscall
   instruction (or int 0x80, the older and slower way).
   Arguments go in rdi, rsi and rdx; the result comes back in rax.
   -1 means the call failed. */
#define SYS_EXIT        0   /* exit(code)                                */
#define SYS_WRITE       1   /* write(text, length): to the screen        */
#define SYS_SLEEP       2   /* sleep(milliseconds)                       */
#define SYS_GETPID      3   /* getpid() -> thread id                     */
#define SYS_UPTIME      4   /* uptime() -> milliseconds                  */
#define SYS_OPEN        5   /* open(path, mode) -> file number           */
#define SYS_READ        6   /* read(file, buffer, length) -> bytes read  */
#define SYS_WRITE_FILE  7   /* write_file(file, data, length) -> bytes   */
#define SYS_CLOSE       8   /* close(file)                               */
#define SYS_ARGS        9   /* args(buffer, size) -> length              */
#define SYS_GETENV     10   /* getenv(name, buffer, size) -> length      */
#define SYS_BUGGY_PEEK 11   /* demo only: a kernel bug that reads a pointer (step 39) */
#define SYS_BUGGY_CALL 12   /* demo only: a kernel bug that calls a pointer (step 39) */
#define SYS_MEMORY     13   /* memory(pages) -> address: resize the heap (step 44) */
/* Sockets (step 51). read, write_file and close work on them too. */
#define SYS_SOCKET     14   /* socket(type) -> file number               */
#define SYS_BIND       15   /* bind(socket, port)                        */
#define SYS_LISTEN     16   /* listen(socket)                            */
#define SYS_ACCEPT     17   /* accept(socket, address) -> file number    */
#define SYS_CONNECT    18   /* connect(socket, address)                  */
#define SYS_SENDTO     19   /* sendto(socket, data, length, address) -> bytes */
#define SYS_RECVFROM   20   /* recvfrom(socket, buffer, size, address) -> bytes */
#define SYS_TIMEOUT    21   /* timeout(socket, ms): how long reads wait  */

/* Windows on the desktop (step 56). */
#define SYS_WINDOW     22   /* window(width, height, title) -> file number */
#define SYS_DRAW       23   /* draw(window, pixels): show a whole new picture */
#define SYS_EVENT      24   /* event(window, event, ms) -> 1, or 0 if none came */
#define SYS_NICE       25   /* nice(value): this thread's priority, -10 to 10 */

/* An address and port, as programs pass them to the socket calls. */
struct net_address {
    uint32_t ip;                    /* 10.0.2.15 is 0x0A00020F            */
    uint16_t port;
    uint16_t unused;
};

/* The standard file descriptors every program starts with. */
#define STDIN  0
#define STDOUT 1
#define STDERR 2

/* Modes for SYS_OPEN. */
#define OPEN_READ   0       /* read an existing file                     */
#define OPEN_WRITE  1       /* write from the start: make it, or empty it */
#define OPEN_APPEND 2       /* write at the end: make it if needed       */

struct thread;

/* Open standard input, output and errors (file descriptors 0, 1 and 2)
   for a new program. False if out of memory. */
bool syscall_open_standard(struct thread *t);

/* Close every file a program that ended left open, sockets included
   (step 51). Never waits: the idle thread calls it. */
void syscall_close_all(struct thread *t);

/* Let programs use the syscall instruction on this CPU (beside int 0x80,
   which still works). Each CPU calls it once. */
void syscall_init_cpu(void);

/* Called by interrupt_dispatch for vector 0x80, and by syscall_entry.asm
   for the syscall instruction, with the same kind of frame. */
void syscall_dispatch(struct interrupt_frame *frame);
