/* POSIX unistd.h: files, processes, ids and the rest. Every function
   returns -1 and sets errno when it fails. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

extern char **environ;

ssize_t read(int fd, void *buffer, size_t count);
ssize_t write(int fd, const void *data, size_t count);
int close(int fd);
off_t lseek(int fd, off_t offset, int whence);
int dup(int fd);
int dup2(int fd, int to);
int pipe(int fds[2]);
int pipe2(int fds[2], int flags);
int access(const char *path, int mode);
int unlink(const char *path);
int rmdir(const char *path);
int link(const char *existing, const char *path);
int symlink(const char *target, const char *path);
ssize_t readlink(const char *path, char *buffer, size_t size);
int chdir(const char *path);
char *getcwd(char *buffer, size_t size);
int ftruncate(int fd, off_t length);
int isatty(int fd);
void sync(void);

pid_t fork(void);
int execve(const char *path, char *const argv[], char *const envp[]);
int execv(const char *path, char *const argv[]);
int execvp(const char *file, char *const argv[]);
int execl(const char *path, const char *arg, ...);
int execlp(const char *file, const char *arg, ...);
__attribute__((noreturn)) void _exit(int code);
pid_t getpid(void);
pid_t getppid(void);
pid_t setsid(void);
pid_t getsid(pid_t pid);
int setpgid(pid_t pid, pid_t pgid);
pid_t getpgid(pid_t pid);
pid_t getpgrp(void);
/* Which process group is in the foreground of the terminal `fd`: it gets
   Ctrl+C and Ctrl+Z, and may read. Not on the text console (ENOTTY). */
pid_t tcgetpgrp(int fd);
int tcsetpgrp(int fd, pid_t pgid);

uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int setuid(uid_t uid);
int seteuid(uid_t uid);
int setgid(gid_t gid);
int setegid(gid_t gid);
int chown(const char *path, uid_t owner, gid_t group);   /* -1 (as uid_t) keeps one */
int fchown(int fd, uid_t owner, gid_t group);

unsigned sleep(unsigned seconds);
int usleep(uint64_t microseconds);
int pause(void);
unsigned alarm(unsigned seconds);

int brk(void *end);
void *sbrk(intptr_t increment);
int getpagesize(void);

/* Options: "ab:c" means -a, -b VALUE and -c. getopt returns each option's
   letter, '?' for one not in the list (or ':' for a missing value if the
   list starts with ':'), and -1 after the last; optind is then the first
   argument that is not an option. "--" ends the options. */
extern char *optarg;
extern int optind, opterr, optopt;
int getopt(int argc, char *const argv[], const char *options);
