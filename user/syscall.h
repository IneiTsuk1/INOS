/* The system calls, wrapped as C functions for user programs.
   Each one puts the call number in rax and the arguments in rdi, rsi, rdx
   and r10, runs the syscall instruction, and returns what the kernel left
   in rax. syscall itself overwrites rcx (with the return address) and r11
   (with the flags), so the compiler is told they change.

   int 0x80 still works too, and does the same, but costs more: it goes
   through the IDT like an interrupt. sysbench measures both. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SYS_EXIT    0
#define SYS_WRITE   1
#define SYS_SLEEP   2
#define SYS_GETPID  3
#define SYS_UPTIME  4
#define SYS_OPEN        5
#define SYS_READ        6
#define SYS_WRITE_FILE  7
#define SYS_CLOSE       8
#define SYS_ARGS        9
#define SYS_GETENV     10
#define SYS_BUGGY_PEEK 11              /* demo only (step 39) */
#define SYS_BUGGY_CALL 12              /* demo only (step 39) */
#define SYS_MEMORY     13              /* step 44 */
#define SYS_SOCKET     14              /* sockets: step 51 */
#define SYS_BIND       15
#define SYS_LISTEN     16
#define SYS_ACCEPT     17
#define SYS_CONNECT    18
#define SYS_SENDTO     19
#define SYS_RECVFROM   20
#define SYS_TIMEOUT    21
#define SYS_WINDOW     22              /* windows: step 56 */
#define SYS_DRAW       23
#define SYS_EVENT      24
#define SYS_NICE       25              /* priorities */

/* Every program starts with these three open (step 28). */
#define STDIN  0                    /* standard input: a pipe, or the keyboard */
#define STDOUT 1                    /* standard output: the screen, or a pipe  */
#define STDERR 2                    /* standard error: for error messages      */

#define OPEN_READ   0       /* read an existing file                      */
#define OPEN_WRITE  1       /* write from the start: make it, or empty it */
#define OPEN_APPEND 2       /* write at the end: make it if needed        */

static inline int64_t syscall2(uint64_t number, uint64_t arg1, uint64_t arg2) {
    int64_t result;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(number), "D"(arg1), "S"(arg2)
                      : "rcx", "r11", "memory");
    return result;
}

/* The same, with a third argument in rdx. */
static inline int64_t syscall3(uint64_t number, uint64_t arg1, uint64_t arg2, uint64_t arg3) {
    int64_t result;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(number), "D"(arg1), "S"(arg2), "d"(arg3)
                      : "rcx", "r11", "memory");
    return result;
}

/* With a fourth argument, in r10 (step 51). Linux uses r10 too: its
   syscall instruction overwrites rcx, where C would put it. */
static inline int64_t syscall4(uint64_t number, uint64_t arg1, uint64_t arg2, uint64_t arg3,
                               uint64_t arg4) {
    int64_t result;
    register uint64_t r10 __asm__("r10") = arg4;
    __asm__ volatile ("syscall"
                      : "=a"(result)
                      : "a"(number), "D"(arg1), "S"(arg2), "d"(arg3), "r"(r10)
                      : "rcx", "r11", "memory");
    return result;
}

static inline __attribute__((noreturn)) void exit(int code) {
    syscall2(SYS_EXIT, code, 0);
    for (;;) { }                    /* never reached */
}

static inline int64_t write(const char *text, uint64_t length) {
    return syscall2(SYS_WRITE, (uint64_t)text, length);
}

static inline void sleep(uint64_t milliseconds) {
    syscall2(SYS_SLEEP, milliseconds, 0);
}

static inline int getpid(void) {
    return syscall2(SYS_GETPID, 0, 0);
}

static inline uint64_t uptime(void) {
    return syscall2(SYS_UPTIME, 0, 0);
}

/* Files. Each returns -1 if it fails. */
static inline int open(const char *path, int mode) {
    return syscall2(SYS_OPEN, (uint64_t)path, mode);
}

static inline int64_t read(int file, void *buffer, uint64_t length) {
    return syscall3(SYS_READ, file, (uint64_t)buffer, length);
}

static inline int64_t write_file(int file, const void *data, uint64_t length) {
    return syscall3(SYS_WRITE_FILE, file, (uint64_t)data, length);
}

static inline int close(int file) {
    return syscall2(SYS_CLOSE, file, 0);
}

/* Copy the program's arguments (the text after its name) into `buffer`. */
/* Set this program's priority: -10 runs first, 0 is normal, 10 runs last. */
static inline int nice(int value) {
    return (int)syscall2(SYS_NICE, (uint64_t)(int64_t)value, 0);
}

static inline int64_t args(char *buffer, uint64_t size) {
    return syscall2(SYS_ARGS, (uint64_t)buffer, size);
}

/* Copy the value of exported variable `name` into `buffer`. -1 if there
   is no such variable. getenv("", ...) gives all of them, one per line. */
static inline int64_t getenv(const char *name, char *buffer, uint64_t size) {
    return syscall3(SYS_GETENV, (uint64_t)name, (uint64_t)buffer, size);
}

/* An error message: to standard error, so it is not lost in a pipe. */
/* Make the program's heap `pages` pages long; 0 gives it all back.
   Returns the heap's address, or -1 (step 44). */
static inline void *memory(uint64_t pages) {
    return (void *)syscall2(SYS_MEMORY, pages, 0);
}

/* ---- Sockets (step 51) ----------------------------------------------------
   A socket is a file number, like an open file: read, write_file and
   close work on a TCP socket once it is connected. Each call returns -1
   if it fails. */
#define SOCKET_TCP 1                /* a byte stream                    */
#define SOCKET_UDP 2                /* single datagrams                 */

/* An IPv4 address and a port. 10.0.2.2 is 0x0A000202. */
struct net_address {
    uint32_t ip;
    uint16_t port;
    uint16_t unused;
};

static inline int socket(int type) {
    return syscall2(SYS_SOCKET, type, 0);
}

/* Choose the socket's own port: a server's, or where UDP replies come. */
static inline int bind(int s, uint16_t port) {
    return syscall2(SYS_BIND, s, port);
}

/* TCP: take connections to the bound port from now on. */
static inline int listen(int s) {
    return syscall2(SYS_LISTEN, s, 0);
}

/* TCP: wait for a connection. Returns a new socket for it, and puts who
   it is from in *from (if from is not NULL). */
static inline int accept(int s, struct net_address *from) {
    return syscall2(SYS_ACCEPT, s, (uint64_t)from);
}

/* TCP: connect to a server, waiting up to 3 seconds. */
static inline int connect(int s, const struct net_address *to) {
    return syscall2(SYS_CONNECT, s, (uint64_t)to);
}

/* UDP: send one datagram to `to`. */
static inline int64_t sendto(int s, const void *data, uint64_t length,
                             const struct net_address *to) {
    return syscall4(SYS_SENDTO, s, (uint64_t)data, length, (uint64_t)to);
}

/* UDP: wait for one datagram; who sent it goes in *from. */
static inline int64_t recvfrom(int s, void *buffer, uint64_t size, struct net_address *from) {
    return syscall4(SYS_RECVFROM, s, (uint64_t)buffer, size, (uint64_t)from);
}

/* Make reads on the socket give up after `ms` milliseconds (0: never). */
static inline int timeout(int s, uint64_t ms) {
    return syscall2(SYS_TIMEOUT, s, ms);
}

static inline void print_error(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    write_file(STDERR, text, length);
}

/* Two helpers built on write: print a string, and print a number. */
static inline void print(const char *text) {
    uint64_t length = 0;
    while (text[length]) length++;
    write(text, length);
}

static inline void print_number(uint64_t value) {
    char digits[20];
    int count = 0;
    do {
        digits[19 - count++] = '0' + value % 10;
        value /= 10;
    } while (value);
    write(digits + 20 - count, count);
}

static inline void print_hex(uint64_t value) {
    char digits[18] = "0x";
    for (int i = 0; i < 16; i++) {
        digits[17 - i] = "0123456789abcdef"[value & 0xF];
        value >>= 4;
    }
    write(digits, 18);
}
