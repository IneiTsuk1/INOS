/* See machine.h. */
#include "machine.h"
#include "libc.h"

void machine_describe(struct machine_info *out) {
    struct utsname name;
    struct sysinfo s = { 0 };
    char line[160];
    memset(out, 0, sizeof(*out));
    if (uname(&name) == 0) snprintf(out->system, sizeof(out->system), "%.15s %.30s", name.sysname, name.release);
    sysinfo(&s);
    uint64_t unit = s.mem_unit ? s.mem_unit : 1;
    out->cpus = (int)s.cpus;
    out->memory = s.totalram * unit;
    out->memory_free = s.freeram * unit;
    out->up_s = (uint64_t)s.uptime;
    out->threads = (int)s.procs;
    FILE *f = fopen("/proc/cpuinfo", "re");
    while (f && fgets(line, sizeof(line), f)) if (sscanf(line, "CPU model: %63[^\n]", out->processor) == 1) break;
    if (f) fclose(f);
}

/* ---- What it does now ---- */

static bool read_counters(struct machine_counters *c) {
    char line[80], name[24];
    unsigned long value;
    int cpu;
    FILE *f = fopen("/proc/stat", "re");
    if (f == NULL) return false;
    *c = (struct machine_counters){ 0 };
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
        } else if (c->disk_count < MOST_DISKS) {
            struct traffic *d = &c->disks[c->disk_count];
            if (sscanf(line, "disk %15s %lu %lu", d->name, &d->in, &d->out) == 3) {
                d->in *= 1024;
                d->out *= 1024;
                c->disk_count++;
            }
        }
        if (sscanf(line, "net %lu %lu", &c->net.out, &c->net.in) == 2) c->has_net = true;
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
        sscanf(line, "SwapTotal: %lu", &m->swap_kb);
        sscanf(line, "SwapFree: %lu", &m->swap_free_kb);
    }
    fclose(f);
}

static void read_speed(struct machine *m) {
    char line[80];
    unsigned long mhz, sum = 0, count = 0;
    int cpu;
    FILE *f = fopen("/proc/cpupower", "re");
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "cpu%d-mhz %lu", &cpu, &mhz) != 2) continue;
        sum += mhz;
        count++;
    }
    if (f) fclose(f);
    m->mhz = count ? (int)(sum / count) : 0;
}

/* `t` is what it is now: how much a second is that since `was`, `passed` microseconds ago? */
static void traffic_rate(struct traffic *t, const struct traffic *was, double passed) {
    if (was == NULL || passed <= 0 || t->in < was->in || t->out < was->out) return;     /* it is new */
    t->in_s = (double)(t->in - was->in) * 1e6 / passed;
    t->out_s = (double)(t->out - was->out) * 1e6 / passed;
}

static const struct traffic *disk_in(const struct machine_counters *c, const char *name) {
    for (int i = 0; i < c->disk_count; i++) if (strcmp(c->disks[i].name, name) == 0) return &c->disks[i];
    return NULL;
}

static const struct task *task_with(const struct task *tasks, int count, int id) {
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
        struct task *same = t.kernel ? NULL : (struct task *)task_with(out, count, process);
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

bool machine_look(struct machine *m) {
    const struct machine_counters before = m->before;
    const struct task *old = m->old_tasks;
    struct machine_counters now;
    int old_count = m->task_count;
    if (!read_counters(&now)) return false;
    memcpy(m->old_tasks, m->tasks, sizeof(m->old_tasks));
    read_memory(m);
    read_speed(m);
    m->task_count = read_tasks(m->tasks);
    m->cpus = now.cpus;
    m->up_s = (double)now.now / 1e6;
    double all = (double)(now.now - before.now) * now.cpus, idle = (double)(now.idle - before.idle);
    m->busy = before.now == 0 || all <= 0 || idle > all ? 0 : 100 * (all - idle) / all;
    double passed = (double)(now.now - before.now);
    m->disk_count = now.disk_count;
    m->has_net = now.has_net;
    m->net = now.net;
    if (before.now) traffic_rate(&m->net, before.has_net ? &before.net : NULL, passed);
    for (int i = 0; i < now.disk_count; i++) {
        m->disks[i] = now.disks[i];
        if (before.now) traffic_rate(&m->disks[i], disk_in(&before, now.disks[i].name), passed);
    }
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
    m->before = now;
    return true;
}
