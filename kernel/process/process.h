#pragma once
#include <stdbool.h>
#include <stdint.h>

struct thread;
struct interrupt_frame;
struct program_args;

/* What a parent knows about a child it started (spawn or fork): shared by
   the two, and freed when both have let go. */
struct child_status {
    int id;
    int parent_id;
    int pgid;                       /* its process group when it ended   */
    int code;                       /* the exit code: 128 + the signal if one ended it */
    int signal;                     /* the signal that ended it, or 0    */
    int event;                      /* a stop or continue not yet reported (waitpid) */
    int stop_signal;
    bool done;
    int refs;
    /* Debuggers (trace.h). A parent that watches its child uses their record;
       for another program the debugger gets one more, among its children. */
    bool watched;                   /* the one whose record this is watches the program, */
    bool started;                   /* having started it (TRACEME), */
    bool attached;                  /* or it is a debugger's extra record (ATTACH): */
    struct child_status *program;   /* then the program's own, until that ended, */
    struct child_status *debugger;  /* which has the extra one here */
    struct child_status *next;      /* the parent's next younger child */
};

#define CHILD_STOPPED   1
#define CHILD_CONTINUED 2
#define CHILD_TRACED    3           /* stopped for its debugger */

/* spawn: start the program at `path` (a name without '/' is looked for
   in /bin first) with `args`, as a child of the running program. Returns
   the child's thread id, or -errno. */
int64_t process_spawn(const char *path, const char *args, const int fds[3], int nice);

/* fork: a copy of the running program, from the system call in `frame`,
   sharing its pages copy-on-write. Returns the child's id (the child sees
   0), or -errno. */
int64_t process_fork(const struct interrupt_frame *frame);

/* waitpid: wait for a child to end (or stop, or continue, with WUNTRACED
   and WCONTINUED). `id` > 0: that child; -1: any; 0: any in our process
   group; < -1: any in group -id. Returns its id with its POSIX wait status
   in *status; 0 with WNOHANG if none is ready; or -errno. */
int64_t process_waitpid(int64_t id, int *status, int options);

/* Is `id` a child of `parent` that it has not waited for yet? */
bool process_is_child(struct thread *parent, int id);

/* The old wait (for spawn's users): the shell-style exit code. */
int64_t process_wait(int64_t id, int *code);

/* execve: become the program at `path` (exactly that path) with
   `args`. Returns only on failure, with -errno. */
int64_t process_execve(const char *path, struct program_args *args);

/* A program has ended (thread.c, for exit, a crash or a kill): tell its
   parent. Takes over the thread's reference to `status`. */
void process_ended(struct child_status *status);

/* A child stopped (SIGSTOP) or went on (SIGCONT): tell its parent.
   process_continued takes over a reference to `status` that the caller
   added (the child may end meanwhile). */
void process_stopped(struct child_status *status, int sig);
void process_continued(struct child_status *status);

/* For debuggers. Program `id`'s stops are for `debugger`'s waitpid from now on:
   0, -EPERM (somebody watches it, or nobody ever waits for it) or -ESRCH. With id
   0: the debugger's child `me`, which starts to be watched by its parent. */
int64_t process_watch(struct thread *debugger, int id);
int64_t process_watch_me(struct thread *me);
void process_unwatch(struct thread *debugger, int id);
void process_unwatch_me(struct thread *me);
/* The program stopped for its debugger, with `sig`: tell it. */
void process_traced(struct thread *p, int sig);
void process_traced_id(struct thread *debugger, int id, int sig);
/* A program that `debugger` watches, or 0; and whether the debugger started it. */
int process_next_watched(struct thread *debugger, bool *started);

/* A parent has ended: let go of its children's records (the reaper). */
void process_forget_children(struct thread *t);
