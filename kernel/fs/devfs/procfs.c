#include "procfs.h"
#include "blockdev.h"
#include "crypt.h"
#include "bcache.h"
#include "cmdline.h"
#include "cpu.h"
#include "cpu_features.h"
#include "cpupower.h"
#include "devices.h"
#include "dhcp.h"
#include "netdev.h"
#include "heap.h"
#include "idt.h"
#include "journal.h"
#include "module.h"
#include "ipv6.h"
#include "irq.h"
#include "kstack.h"
#include "mutex.h"
#include "neighbour.h"
#include "net.h"
#include "pmm.h"
#include "print.h"
#include "sched_stats.h"
#include "string.h"
#include "swap.h"
#include "thread.h"
#include "timer.h"
#include "tsc.h"
#include "vmm.h"

/* Node ids:
     1                    the /proc directory
     2 ..                 its files (files[] below), id = 2 + index
     (pid + 1) << 8         the directory /proc/PID (pid 0 is the shell)
     (pid + 1) << 8 | 1 + k the file pid_files[k] in it
   The text of a file is made when it is looked up (for its size) and
   again when it is read: it may have changed in between, so a read gives
   at most the size seen at lookup, which is what cat expects. */

#define ROOT_ID 1
#define PID_SHIFT 8
#define PID_ID(pid) ((uint64_t)((pid) + 1) << PID_SHIFT)
#define ID_PID(id)  ((int)((id) >> PID_SHIFT) - 1)      /* -1: not a pid's */

static int proc_dummy;              /* the instance: /proc has no state */

void *procfs_instance(void) {
    return &proc_dummy;
}

/* ---- What the files say ------------------------------------------------- */

static void show_meminfo(int pid) {
    (void)pid;
    struct pmm_stats p;
    pmm_get_stats(&p);
    uint64_t mapped, returned, areas, pages, whole;
    heap_stats(&mapped, &returned);
    vmalloc_stats(&areas, &pages, &whole);
    kprintf("MemTotal:     %lu kB\n", p.total_frames * 4);
    kprintf("MemFree:      %lu kB\n", p.free_frames * 4);
    kprintf("Reserved:     %lu kB\n", p.reserved_frames * 4);
    kprintf("PageCaches:   %lu kB\n", p.cached * 4);
    struct bcache_stats blocks;
    bcache_get_stats(&blocks);
    kprintf("DiskCache:    %lu kB\n", blocks.pages * BCACHE_BLOCK_SIZE / 1024);
    kprintf("Journals:     %lu kB\n", journal_buffers() * 4);      /* a page each */
    kprintf("HeapMapped:   %lu kB\n", mapped / 1024);
    kprintf("VmallocPages: %lu\n", pages);
    if (swap_enabled()) {
        struct swap_stats s;
        swap_get_stats(&s);
        kprintf("SwapTotal:    %lu kB\n", s.slots * 4);
        kprintf("SwapFree:     %lu kB\n", (s.slots - s.used) * 4);
    } else {
        kprintf("SwapTotal:    0 kB\nSwapFree:     0 kB\n");
    }
}

/* The same for programs, one fact a line: NAME VALUE, in kB. First what all of
   RAM is used for (pmm.h; together that is `total`), then how many kernel
   stacks there are and the most bytes that one has used, and how many
   mappings the policy refused (mapping.h). */
static void show_memory(int pid) {
    (void)pid;
    struct pmm_stats p;
    pmm_get_stats(&p);
    kprintf("total %lu\n", p.total_frames * 4);
    for (int o = 0; o < PAGE_OWNERS; o++) kprintf("%s %lu\n", pmm_owner_name(o), p.owned[o] * 4);
    int count;
    uint64_t deepest;
    char name[16];
    kstack_stats(&count, &deepest, name);
    kprintf("stack-count %d\nstack-size %d\nstack-deepest %lu\nrefused-mappings %lu\n", count, KSTACK_SIZE,
            deepest, vmm_refused());
}

static void show_uptime(int pid) {
    (void)pid;
    uint64_t t = timer_ticks();
    kprintf("%lu.%02lu\n", t / 100, t % 100);
}

static void show_cpuinfo(int pid)    { (void)pid; cpu_list(); cpu_features_list(); }
static void show_mounts(int pid)     { (void)pid; vfs_list_mounts(); }
static void show_disks(int pid)      { (void)pid; blockdev_list(); }
static void show_interrupts(int pid) { (void)pid; irq_list(); }
static void show_locks(int pid)      { (void)pid; locks_list(); }
static void show_threads(int pid)    { (void)pid; thread_list(); }
static void show_sched(int pid)      { (void)pid; sched_show(); }

static void show_cache(int pid) {
    (void)pid;
    struct bcache_stats s;
    bcache_get_stats(&s);
    kprintf("enabled:   %s\nblocks:    %lu of %lu\nhits:      %lu\nmisses:    %lu\n"
            "evictions: %lu\nwrites:    %lu\ndirty:     %lu\nread-ahead: %lu\nmapped:    %lu\n",
            s.enabled ? "yes" : "no", s.used, s.capacity, s.hits, s.misses, s.evictions,
            s.writes, s.dirty, s.read_ahead, s.mapped);
}

static const char *state_name(enum thread_state state) {
    switch (state) {
    case THREAD_READY:    return "ready";
    case THREAD_RUNNING:  return "running";
    case THREAD_SLEEPING: return "sleeping";
    case THREAD_BLOCKED:  return "blocked";
    case THREAD_DEAD:     return "dead";
    case THREAD_NEW:      return "new";
    }
    return "?";
}

#define SNAPSHOT_MAX 256

/* The facts of thread `pid`, or false if it is gone. */
static bool info_of(int pid, struct thread_info *out) {
    struct thread_info *all = kmalloc(SNAPSHOT_MAX * sizeof(*all));
    if (all == NULL) return false;
    int n = thread_snapshot(all, SNAPSHOT_MAX);
    bool found = false;
    for (int i = 0; i < n && !found; i++) {
        if (all[i].id == pid) {
            *out = all[i];
            found = true;
        }
    }
    kfree(all);
    return found;
}

static void show_class(const struct thread_info *t) {
    if (t->policy == SCHED_DEADLINE) {
        kprintf("Class:   reserved, %lu us in every %lu us on CPU %d (missed %lu times, wanted more %lu times)\n",
                tsc_to_us(t->reserve.runtime), tsc_to_us(t->reserve.period), t->reserve.cpu, t->reserve.missed,
                t->reserve.overran);
    } else {
        kprintf("Class:   %s\n", t->policy == SCHED_IDLE ? "idle" : "normal");
    }
    if (t->limit) kprintf("CpuLimit: %d%%%s\n", t->limit, t->throttled ? " (it waits for that now)" : "");
}

static void show_status(int pid) {
    struct thread_info t;
    if (!info_of(pid, &t)) return;
    kprintf("Name:    %s\nState:   %s\nPid:     %d\nPPid:    %d\nPgid:    %d\n"
            "Kind:    %s\nCpu:     %d\nNice:    %d\nCpuTime: %lu us\n",
            t.name, state_name(t.state), t.id, t.parent, t.group,
            t.program ? "program" : "kernel thread", t.cpu, t.nice, tsc_to_us(t.run_tsc));
    show_class(&t);
    kprintf("Switches: %lu\nPreempted: %lu\nLoans:   %lu\nWaited:  %lu us\nWorstWait: %lu us\n",
            t.switches, t.preempted, t.loans, tsc_to_us(t.wait_tsc), tsc_to_us(t.worst_wait_tsc));
}

/* For programs that draw how busy the machine is: the time now in
   microseconds, a "cpuN NAME VALUE" line for each thing that is known of each
   CPU (sched_stats.c), how many system calls ended their program because of a
   mistake of the kernel's, a "disk NAME READ WRITTEN" line for each whole disk
   (kB), and "net SENT RECEIVED" (bytes) if there is a network card. */
static void show_stat(int pid) {
    (void)pid;
    kprintf("now %lu\n", tsc_to_us(tsc_now()));
    sched_show_stat();
    kprintf("kernel_faults %lu\n", idt_kernel_faults());
    blockdev_show_stat();
    if (!netdev_present()) return;
    uint64_t sent, received;
    netdev_traffic(&sent, &received);
    kprintf("net %lu %lu\n", sent, received);
}

/* Every thread, for programs: id, process, parent, user, state, CPU, nice, CPU
   time in microseconds, memory in kB, and the name, which is last. The
   threads of one process share its memory. Kernel threads have process 0. */
static void show_tasks(int pid) {
    (void)pid;
    struct thread_info *all = kmalloc(SNAPSHOT_MAX * sizeof(*all));
    if (all == NULL) return;
    int n = thread_snapshot(all, SNAPSHOT_MAX);
    for (int i = 0; i < n; i++) {
        const struct thread_info *t = &all[i];
        kprintf("%d %d %d %u %s %d %d %lu %lu %s\n", t->id, t->program ? t->process : 0, t->parent, t->uid,
                state_name(t->state), t->cpu, t->nice, tsc_to_us(t->run_tsc), t->pages * 4, t->name);
    }
    kfree(all);
}

/* What each program may do: id, user, the CAP_ bits it has and those it can
   ever have, the DENY_ bits it gave up (all three in hex), and the name. */
static void show_caps(int pid) {
    (void)pid;
    struct thread_info *all = kmalloc(SNAPSHOT_MAX * sizeof(*all));
    if (all == NULL) return;
    int n = thread_snapshot(all, SNAPSHOT_MAX);
    for (int i = 0; i < n; i++) {
        const struct thread_info *t = &all[i];
        if (!t->program || t->id != t->process) continue;
        kprintf("%d %u %x %x %x %s\n", t->id, t->uid, t->caps, t->caps_limit, t->denied, t->name);
    }
    kfree(all);
}

/* How this machine is set up on the network; nothing if it is not. */
static void show_net(int pid) {
    (void)pid;
    char text[INET_TEXT];
    struct ipv6_config v6;
    ipv6_get_config(&v6);
    if (!addr_is_zero(v6.link_local)) kprintf("IPv6 here: %s\n", addr_text(v6.link_local, text));
    if (!addr_is_zero(v6.address)) kprintf("IPv6: %s/%d\n", addr_text(v6.address, text), v6.prefix_length);
    if (!addr_is_zero(v6.gateway)) kprintf("IPv6 gateway: %s\n", addr_text(v6.gateway, text));
    if (!addr_is_zero(v6.dns)) kprintf("IPv6 DNS: %s\n", addr_text(v6.dns, text));
    if (net.address == 0) return;
    kprintf("From:    %s\n", net.fixed ? "a fixed setting" : net.lease_seconds ? "DHCP" : "the built-in setting");
    kprintf("Address: %s\n", ip_text(net.address, text));
    kprintf("Netmask: %s\n", ip_text(net.netmask, text));
    kprintf("Gateway: %s\n", ip_text(net.gateway, text));
    kprintf("DNS:     %s\n", ip_text(net.dns, text));
}

/* The network card itself, whether it has an address or not; nothing if
   there is no card. */
static void show_netcard(int pid) {
    (void)pid;
    char text[18];
    struct netdev_stats card;
    if (!netdev_present()) return;
    netdev_stats(&card);
    kprintf("MAC:      %s\n", mac_text(net.mac, text));
    kprintf("Link:     %s\n", netdev_link_up() ? "up" : "down");
    kprintf("Lease:    %u s\n", net.lease_seconds);
    kprintf("Left:     %u s\n", dhcp_seconds_left());
    kprintf("Sent:     %lu\nReceived: %lu\nDropped:  %lu\n", card.sent, card.received, card.dropped);
}

/* Every TCP connection and UDP port, for netstat: PROTOCOL LOCAL REMOTE STATE,
   and the bytes that nobody read or acknowledged yet. */
static void show_connections(int pid) {
    (void)pid;
    net_list_connections(false);
}

/* The machines on our network that we know, for arp: ADDRESS MAC STATE, and
   the seconds since we heard from it. */
static void show_neighbours(int pid) {
    (void)pid;
    neighbour_list();
}

/* The disks and what is mounted, for programs. A line for each disk and
   partition, with what it is a part of ("-": nothing), its size in kB, ro or
   rw, how many transfers failed, and the model, which is last:
     disk NAME PARENT KB rw|ro FAILED MODEL
   one for each that has a file system (or is encrypted), and whether that is marked
   as inos's own (fsprobe.h):
     holds NAME TYPE inos|other
   one for each open encrypted disk, with the one that it is the contents of:
     opened NAME DISK
   and one for each mount, with the path last:
     mount SOURCE TYPE USERS PATH */
static void volume_line(const char *path, const char *type, const char *source, int users, bool read_only, void *context) {
    (void)context;
    (void)read_only;                                /* statvfs says so */
    kprintf("mount %s %s %d %s\n", source, type, users, path);
}

static void show_volumes(int pid) {
    (void)pid;
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL) continue;                    /* it was pulled out */
        uint64_t offset;
        const struct blockdev *whole = blockdev_disk(d, &offset);
        kprintf("disk %s %s %lu %s %lu %s\n", d->name, d->parent ? d->parent->name : "-", d->sectors / 2,
                whole->read_only ? "ro" : "rw", whole->failures, whole->model[0] ? whole->model : "-");
        if (d->holds[0]) kprintf("holds %s %s %s\n", d->name, d->holds, d->ours ? "inos" : "other");
        const struct blockdev *under = crypt_under(d);
        if (under) kprintf("opened %s %s\n", d->name, under->name);
    }
    vfs_each_mount(volume_line, NULL);
}

static void show_devices(int pid)    { (void)pid; devices_show(); }
static void show_modules(int pid)    { (void)pid; module_list(); }

static void show_cmdline(int pid) {
    (void)pid;
    kprintf("%s\n", cmdline_text());
}

struct proc_file {
    const char *name;
    void (*show)(int pid);
};

static void show_cpupower(int pid)   { (void)pid; cpupower_show(); }

static const struct proc_file files[] = {
    { "meminfo",    show_meminfo },
    { "memory",     show_memory },
    { "uptime",     show_uptime },
    { "cpuinfo",    show_cpuinfo },
    { "mounts",     show_mounts },
    { "disks",      show_disks },
    { "interrupts", show_interrupts },
    { "locks",      show_locks },
    { "threads",    show_threads },
    { "cache",      show_cache },
    { "net",        show_net },
    { "netcard",    show_netcard },
    { "connections", show_connections },
    { "neighbours", show_neighbours },
    { "volumes",    show_volumes },
    { "devices",    show_devices },
    { "stat",       show_stat },
    { "tasks",      show_tasks },
    { "sched",      show_sched },
    { "cpupower",   show_cpupower },
    { "caps",       show_caps },
    { "cmdline",    show_cmdline },
    { "modules",    show_modules },
};
#define FILE_COUNT (sizeof(files) / sizeof(files[0]))

static const struct proc_file pid_files[] = {
    { "status", show_status },
};
#define PID_FILE_COUNT (sizeof(pid_files) / sizeof(pid_files[0]))

/* Which file an id names, and for which pid. NULL for a directory. */
static const struct proc_file *file_of(uint64_t id, int *pid) {
    *pid = ID_PID(id);
    uint64_t low = id & ((1u << PID_SHIFT) - 1);
    if (*pid < 0) return id >= 2 && id - 2 < FILE_COUNT ? &files[id - 2] : NULL;
    return low >= 1 && low - 1 < PID_FILE_COUNT ? &pid_files[low - 1] : NULL;
}

/* Make a file's text, from kmalloc (the caller frees it). */
static struct captured generate(const struct proc_file *f, int pid) {
    struct captured text = { NULL, 0, 0 };
    struct captured *before = print_into_start(&text);
    f->show(pid);
    print_into_stop(before);
    return text;
}

/* ---- The VFS operations -------------------------------------------------- */

static void make_node(const char *name, uint64_t id, bool directory, uint64_t size,
                      struct vfs_node *out) {
    memset(out, 0, sizeof(*out));
    size_t n = strlen(name);
    if (n >= VFS_NAME_MAX) n = VFS_NAME_MAX - 1;
    memcpy(out->name, name, n);
    out->is_directory = directory;
    out->mode = directory ? VFS_MODE_DIRECTORY | 0555 : VFS_MODE_FILE | 0444;
    out->links = directory ? 2 : 1;
    out->id = id;
    out->size = size;
    out->ops = &procfs_ops;
    out->fs = &proc_dummy;
}

static void file_node(const struct proc_file *f, uint64_t id, int pid, struct vfs_node *out) {
    struct captured text = generate(f, pid);
    make_node(f->name, id, false, text.length, out);
    kfree(text.data);
}

static void procfs_root(void *instance, struct vfs_node *out) {
    (void)instance;
    make_node("/", ROOT_ID, true, 0, out);
}

static bool parse_pid(const char *name, size_t length, int *pid) {
    if (length == 0 || length > 9) return false;
    int value = 0;
    for (size_t i = 0; i < length; i++) {
        if (name[i] < '0' || name[i] > '9') return false;
        value = value * 10 + (name[i] - '0');
    }
    *pid = value;
    return thread_exists(value);
}

static bool procfs_lookup(const struct vfs_node *dir, const char *name, size_t length,
                          struct vfs_node *out) {
    if (dir->id == ROOT_ID) {
        for (size_t i = 0; i < FILE_COUNT; i++) {
            if (strlen(files[i].name) == length && memcmp(files[i].name, name, length) == 0) {
                file_node(&files[i], 2 + i, 0, out);
                return true;
            }
        }
        int pid;
        if (length == 4 && memcmp(name, "self", 4) == 0) {
            pid = process_current()->id;
            char text[12];
            int n = 0;
            for (int v = pid; v > 0 || n == 0; v /= 10) n++;
            for (int v = pid, i = n; i > 0; v /= 10) text[--i] = (char)('0' + v % 10);
            text[n] = '\0';
            make_node(text, PID_ID(pid), true, 0, out);
            return true;
        }
        if (!parse_pid(name, length, &pid)) return false;
        char text[12];
        memcpy(text, name, length);
        text[length] = '\0';
        make_node(text, PID_ID(pid), true, 0, out);
        return true;
    }
    int pid = ID_PID(dir->id);
    if (pid < 0 || (dir->id & ((1u << PID_SHIFT) - 1)) != 0 || !thread_exists(pid)) return false;
    for (size_t i = 0; i < PID_FILE_COUNT; i++) {
        if (strlen(pid_files[i].name) == length && memcmp(pid_files[i].name, name, length) == 0) {
            file_node(&pid_files[i], PID_ID(pid) | (1 + i), pid, out);
            return true;
        }
    }
    return false;
}

static void procfs_list(const struct vfs_node *dir, vfs_visit visit, void *context) {
    struct vfs_node node;
    if (dir->id == ROOT_ID) {
        for (size_t i = 0; i < FILE_COUNT; i++) {
            file_node(&files[i], 2 + i, 0, &node);
            if (!visit(&node, context)) return;
        }
        /* One directory per program (kernel threads too). */
        struct thread_info *all = kmalloc(SNAPSHOT_MAX * sizeof(*all));
        if (all == NULL) return;
        int n = thread_snapshot(all, SNAPSHOT_MAX);
        for (int i = 0; i < n; i++) {
            char text[12];
            int digits = 0;
            for (int v = all[i].id; v > 0 || digits == 0; v /= 10) digits++;
            for (int v = all[i].id, k = digits; k > 0; v /= 10) text[--k] = (char)('0' + v % 10);
            text[digits] = '\0';
            make_node(text, PID_ID(all[i].id), true, 0, &node);
            if (!visit(&node, context)) break;
        }
        kfree(all);
        return;
    }
    int pid = ID_PID(dir->id);
    for (size_t i = 0; pid >= 0 && i < PID_FILE_COUNT && thread_exists(pid); i++) {
        file_node(&pid_files[i], PID_ID(pid) | (1 + i), pid, &node);
        if (!visit(&node, context)) return;
    }
}

static int64_t procfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length) {
    int pid;
    const struct proc_file *f = file_of(file->id, &pid);
    if (f == NULL) return -1;
    struct captured text = generate(f, pid);
    int64_t result = 0;
    if (offset < text.length) {
        uint64_t n = text.length - offset;
        if (n > length) n = length;
        memcpy(buffer, text.data + offset, n);
        result = (int64_t)n;
    }
    kfree(text.data);
    return result;
}

const struct vfs_ops procfs_ops = {
    .type   = "proc",
    .root   = procfs_root,
    .lookup = procfs_lookup,
    .list   = procfs_list,
    .read   = procfs_read,
    .shared_reads = true,
    .live   = true,
};
