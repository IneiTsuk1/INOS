/* spawnbench: how long starting a program takes, and how much of it is
   loaded. It spawns itself 50 times ("spawnbench exit"), and waits for
   each; the copy ends at once. This program carries a 256 KiB table it
   almost never reads, like the parts of a big program a short run never
   reaches: with "loader lazy" (the default) those pages are never read
   from the disk or given memory; with "loader eager" every one is.
   The child reports how many of its pages were loaded, as its exit code. */
#include "libc.h"

static const uint8_t table[256 * 1024] = { [0] = 1, [256 * 1024 - 1] = 2 };

static inline uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

int main(void) {
    char arguments[16];
    args(arguments, sizeof(arguments));
    if (strcmp(arguments, "exit") == 0) {
        struct vm_stats vm;
        vmstat(&vm);
        return (int)vm.image_pages;             /* how many pages it took */
    }
    if (strncmp(arguments, "table ", 6) == 0) return table[atoi(arguments + 6) % sizeof(table)];

    enum { RUNS = 50 };
    int pages = 0;
    uint64_t start = rdtsc(), start_ms = uptime();
    for (int i = 0; i < RUNS; i++) {
        int id = spawn_simple("spawnbench", "exit");
        if (id < 0 || wait_code(id, &pages) != id) {
            printf("spawnbench: run %d failed\n", i);
            return 1;
        }
    }
    uint64_t cycles = (rdtsc() - start) / RUNS, ms = uptime() - start_ms;
    struct stat st;
    stat("/bin/spawnbench", &st);
    printf("spawn + wait: %lu cycles each (%d runs in %lu ms); each child loaded %d pages "
           "of its %lu KiB file\n", cycles, RUNS, ms, pages, (uint64_t)st.st_size / 1024);
    return 0;
}
