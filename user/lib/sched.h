#pragma once
#include <stddef.h>
#include "inos/abi.h"           /* SCHED_..., struct sched_attr */

int sched_yield(void);

/* CPU sets, as Linux: bit n is CPU n. inos has at most 64 CPUs. */
#define CPU_SETSIZE 64
typedef struct { unsigned long bits[CPU_SETSIZE / 64]; } cpu_set_t;
#define CPU_ZERO(set)       ((set)->bits[0] = 0)
#define CPU_SET(cpu, set)   ((set)->bits[0] |= 1UL << (cpu))
#define CPU_CLR(cpu, set)   ((set)->bits[0] &= ~(1UL << (cpu)))
#define CPU_ISSET(cpu, set) (((set)->bits[0] >> (cpu)) & 1)
#define CPU_COUNT(set)      __builtin_popcountl((set)->bits[0])

/* pid 0 is the caller. Returns 0, or -1 with errno set. */
int sched_setaffinity(int pid, size_t size, const cpu_set_t *set);
int sched_getaffinity(int pid, size_t size, cpu_set_t *set);
/* A thread's scheduling class, nice value and reservation (docs/syscalls.md);
   id 0 is the calling thread. Set attr->size to sizeof(*attr) for both. */
int sched_setattr(int id, const struct sched_attr *attr);
int sched_getattr(int id, struct sched_attr *attr);
/* The most CPU time program pid (0: this one) may use, in percent of one CPU;
   0: no limit, -1: leave it. Returns what it was, or -1. */
int cpu_limit(int pid, int percent);
/* The CPU the caller is running on right now. */
int sched_getcpu(void);
