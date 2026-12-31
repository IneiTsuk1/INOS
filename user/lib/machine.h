/* System information (docs/app-api.md): what this machine is, and what it does.
   Any program may ask. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct machine_info {
    char system[48];                    /* the system and its version */
    char processor[64];                 /* what it calls itself, or "" */
    int cpus;
    uint64_t memory, memory_free;       /* bytes */
    uint64_t up_s;                      /* seconds since it started */
    int threads;                        /* of all programs and the kernel */
};
void machine_describe(struct machine_info *out);

/* ---- What it does ---- */
#define MOST_TASKS      256
#define MOST_PROCESSORS 16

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

struct processor {
    double busy;                        /* percent, since the last time */
    int waiting;                        /* programs and threads that want it now */
    unsigned long switches;             /* from one thread to another: in all, */
    double switches_s;                  /*   and a second, since the last time */
    uint64_t idle_us;                   /* since the start */
};

/* A whole disk (storage.h says what it is), or the network card: bytes since the start, and
   a second since the last time. What the system had in memory already is not in them. */
#define MOST_DISKS 16
struct traffic {
    char name[16];                      /* "sda"; "" for the network */
    uint64_t in, out;                   /* read or received, written or sent */
    double in_s, out_s;
};

struct machine_counters {
    uint64_t now, idle;
    int cpus;
    struct processor each[MOST_PROCESSORS];
    struct traffic disks[MOST_DISKS], net;
    int disk_count;
    bool has_net;
};

struct machine {
    int cpus;
    struct processor processors[MOST_PROCESSORS];
    double busy;                        /* percent of all, since the last time */
    unsigned long memory_kb, free_kb;
    unsigned long swap_kb, swap_free_kb;
    int mhz;                            /* how fast the processors run now, on average; 0: not known */
    struct traffic disks[MOST_DISKS], net;
    int disk_count;
    bool has_net;                       /* there is a network card */
    double up_s;
    struct task tasks[MOST_TASKS];
    int task_count;
    /* What it was the last time: for machine_look alone. */
    struct machine_counters before;
    struct task old_tasks[MOST_TASKS];
};

/* Look again, about once a second: "since the last time" is since the last look
   into the same struct, and 0 after the first. That one begins with zeros. It has
   some 60 KB: too much for a thread's stack. False: /proc is not there. */
bool machine_look(struct machine *m);
