/* System Monitor: what the kernel and init say, read again each second. */
#pragma once
#include "libc.h"

#define MOST_TASKS    256
#define MOST_SERVICES 32

/* A program, with all its threads; or one thread of the kernel. */
struct task {
    int id, parent;
    unsigned uid;
    bool kernel;
    int threads, nice;
    char state[12], name[24];
    uint64_t cpu_us;                    /* since it started */
    unsigned long kb;                   /* memory */
    double busy;                        /* percent of the whole machine since the last time */
};

struct service { char name[32], when[16], state[40]; };

#define MOST_PROCESSORS 16

struct processor {
    double busy;                        /* percent, since the last time */
    int waiting;                        /* programs and threads that want it now */
    unsigned long switches;             /* from one thread to another: in all, */
    double switches_s;                  /*   and a second, since the last time */
    uint64_t idle_us;                   /* since the start */
};

struct machine {
    int cpus;
    struct processor processors[MOST_PROCESSORS];
    double busy;                        /* percent of all, since the last time */
    unsigned long memory_kb, free_kb;
    double up_s;
    struct task tasks[MOST_TASKS];
    int task_count;
};

/* Look again. False: /proc is not there. */
bool look(struct machine *m);
int look_at_services(struct service *out, int most);
