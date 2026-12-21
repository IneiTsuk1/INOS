#pragma once
#include <stdbool.h>
#include <stdint.h>

struct thread;
struct spawn_request;

/* What a parent knows about a child it started with spawn: shared by the
   two, and freed when both have let go. */
struct child_status {
    int id;
    int code;                       /* the exit code: 139 if it crashed, 130 if killed */
    bool done;
    int refs;
};

/* spawn: start the program at `path` (a name without '/' is looked for
   in /bin first) with `args`, as a child of the running program. Returns
   the child's thread id, or -1. */
int64_t process_spawn(const char *path, const char *args, const int fds[3], int nice);

/* wait: until child `id` (or any child, for -1) has ended. Returns its id,
   with its exit code in *code; -1 if there is no such child, or the wait
   was interrupted. */
int64_t process_wait(int64_t id, int *code);

/* exec: become the program at `path`. Returns only on failure. */
void process_exec(const char *path, const char *args);

/* A program has ended (thread.c, for exit, a crash or a kill): tell its
   parent. Takes over the thread's reference to `status`. */
void process_ended(struct child_status *status);

/* A parent has ended: let go of its children's records (the reaper). */
void process_forget_children(struct thread *t);

/* Read a whole program file into memory (kmalloc'd), finding a bare name
   in /bin. NULL if there is none. */
uint8_t *process_load_file(const char *cwd, const char *path, uint64_t *size, char *name);
