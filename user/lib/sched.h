#pragma once
#include <stddef.h>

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
/* The CPU the caller is running on right now. */
int sched_getcpu(void);
