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

struct machine {
    int cpus;
    double busy;                        /* percent, since the last time */
    unsigned long memory_kb, free_kb;
    double up_s;
    struct task tasks[MOST_TASKS];
    int task_count;
};

/* Look again. False: /proc is not there. */
bool look(struct machine *m);
int look_at_services(struct service *out, int most);
