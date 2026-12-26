#include "monitor.h"
#include "service.h"

struct counters { uint64_t now, idle; int cpus; struct processor each[MOST_PROCESSORS]; };

static bool read_counters(struct counters *c) {
    char line[80], name[24];
    unsigned long value;
    int cpu;
    FILE *f = fopen("/proc/stat", "re");
    if (f == NULL) return false;
    *c = (struct counters){ 0 };
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "now %lu", &value) == 1) c->now = value;
        else if (sscanf(line, "cpu%d %23s %lu", &cpu, name, &value) == 3) {
            struct processor *p = cpu >= 0 && cpu < MOST_PROCESSORS ? &c->each[cpu] : NULL;
            if (strcmp(name, "idle") == 0) {
                c->idle += value;
                c->cpus++;
                if (p) p->idle_us = value;
            } else if (p && strcmp(name, "ready") == 0) p->waiting = (int)value;
            else if (p && strcmp(name, "switches") == 0) p->switches = value;
        }
    }
    fclose(f);
    return c->now > 0 && c->cpus > 0;
}

static void read_memory(struct machine *m) {
    char line[80];
    FILE *f = fopen("/proc/meminfo", "re");
    if (f == NULL) return;
    while (fgets(line, sizeof(line), f)) {
        sscanf(line, "MemTotal: %lu", &m->memory_kb);
        sscanf(line, "MemFree: %lu", &m->free_kb);
    }
    fclose(f);
}

static struct task *task_with(struct task *tasks, int count, int id) {
    for (int i = 0; i < count; i++) if (tasks[i].id == id) return &tasks[i];
    return NULL;
}

/* The threads of a program are one task here. */
static int read_tasks(struct task *out) {
    char line[160];
    int count = 0;
    FILE *f = fopen("/proc/tasks", "re");
    if (f == NULL) return 0;
    while (fgets(line, sizeof(line), f)) {
        struct task t = { .threads = 1 };
        int process, cpu;
        unsigned long us;
        if (sscanf(line, "%d %d %d %u %11s %d %d %lu %lu %23[^\n]", &t.id, &process, &t.parent, &t.uid, t.state, &cpu, &t.nice,
                   &us, &t.kb, t.name) != 10) continue;
        t.cpu_us = us;
        t.kernel = process == 0;
        struct task *same = t.kernel ? NULL : task_with(out, count, process);
        if (same) {
            same->threads++;
            same->cpu_us += t.cpu_us;
            if (strcmp(t.state, "running") == 0) strcpy(same->state, t.state);
            continue;
        }
        if (!t.kernel) t.id = process;
        if (count < MOST_TASKS) out[count++] = t;
    }
    fclose(f);
    return count;
}

bool look(struct machine *m) {
    static struct counters before;
    static struct task old[MOST_TASKS];
    struct counters now;
    int old_count = m->task_count;
    if (!read_counters(&now)) return false;
    memcpy(old, m->tasks, sizeof(old));
    read_memory(m);
    m->task_count = read_tasks(m->tasks);
    m->cpus = now.cpus;
    m->up_s = (double)now.now / 1e6;
    double all = (double)(now.now - before.now) * now.cpus, idle = (double)(now.idle - before.idle);
    m->busy = before.now == 0 || all <= 0 || idle > all ? 0 : 100 * (all - idle) / all;
    double passed = (double)(now.now - before.now);
    for (int i = 0; i < now.cpus && i < MOST_PROCESSORS; i++) {
        struct processor *p = &m->processors[i];
        *p = now.each[i];
        double idled = (double)(p->idle_us - before.each[i].idle_us);
        if (before.now == 0 || passed <= 0) continue;
        p->busy = idled > passed ? 0 : 100 * (passed - idled) / passed;
        p->switches_s = (double)(p->switches - before.each[i].switches) * 1e6 / passed;
    }
    for (int i = 0; i < m->task_count; i++) {
        struct task *t = &m->tasks[i];
        const struct task *was = task_with(old, old_count, t->id);
        /* A number may belong to another program by now, or a thread ended. */
        uint64_t used = was && strcmp(was->name, t->name) == 0 && was->cpu_us <= t->cpu_us ? t->cpu_us - was->cpu_us : 0;
        t->busy = before.now == 0 || all <= 0 ? 0 : 100 * (double)used / all;
        if (t->busy > 100) t->busy = 100;
    }
    before = now;
    return true;
}

static struct service *place;
static int found, room;

static void one_service(const char *line) {
    struct service s = { 0 };
    if (found < room && sscanf(line, "%31s %15s %39[^,\n]", s.name, s.when, s.state) == 3) place[found++] = s;
}

int look_at_services(struct service *out, int most) {
    place = out;
    room = most;
    found = 0;
    return init_request(INIT_LIST, "", "", one_service) < 0 ? 0 : found;
}
