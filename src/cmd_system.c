/* Commands about the machine, threads and programs. */
#include <stdint.h>
#include "init.h"
#include "shell.h"
#include "acpi.h"
#include "keyboard.h"
#include "print.h"
#include "string.h"
#include "suspend.h"
#include "timer.h"
#include "pmm.h"
#include "io.h"
#include "devguard.h"
#include "driver.h"
#include "dma.h"
#include "iommu.h"
#include "pci.h"
#include "report.h"
#include "ata.h"
#include "blockdev.h"
#include "storage.h"
#include "power.h"
#include "random.h"
#include "serial.h"
#include "sound.h"
#include "usb.h"
#include "vfs.h"
#include "heap.h"
#include "manifest.h"
#include "thread.h"
#include "lock.h"
#include "cpu.h"
#include "kstack.h"
#include "memory.h"
#include "vmm.h"
#include "smpcall.h"
#include "tlb.h"
#include "nmi.h"
#include "smpcall.h"
#include "irq.h"
#include "user.h"
#include "pipe.h"
#include "syscall.h"
#include "line.h"
#include "path.h"
#include "rtc.h"
#include "vars.h"
#include "protect.h"
#include "panic_test.h"
#include "cpu_features.h"
#include "edu.h"
#include "msix.h"
#include "balance.h"
#include "lapic.h"
#include "swap.h"
#include "inos/errno.h"
#include "mmap.h"
#include "path.h"

/* Read a decimal number. False if `text` is not one. */
static bool parse_number(const char *text, uint32_t *out) {
    if (*text < '0' || *text > '9') return false;
    uint32_t value = 0;
    while (*text >= '0' && *text <= '9') value = value * 10 + (*text++ - '0');
    *out = value;
    return *text == '\0';
}

static void cmd_echo(int argc, char **argv) {
    /* Word by word, so a long list such as {001..100} is not cut short. */
    for (int i = 1; i < argc; i++) kprintf(i + 1 < argc ? "%s " : "%s", argv[i]);
    kprintf("\n");
}

static const char *const day_names[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const month_names[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                           "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

static void cmd_date(int argc, char **argv) {
    (void)argc; (void)argv;
    uint32_t now = rtc_now();
    struct date_time t;
    unix_to_date(now, &t);
    kprintf("%s %d %s %d %02d:%02d:%02d UTC\n", day_names[day_of_week(now)], t.day,
            month_names[t.month - 1], t.year, t.hour, t.minute, t.second);
}

static void cmd_whoami(int argc, char **argv) {
    (void)argc; (void)argv;
    /* The kernel shell is the machine's root console: it, and what it
       starts, runs as root. `login` starts a shell as someone else. */
    kprintf("root\n");
}

static void cmd_uptime(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t t = timer_ticks();
    kprintf("Up for %lu.%02lu seconds\n", t / 100, t % 100);
}

static void cmd_mem(int argc, char **argv) {
    (void)argc; (void)argv;
    uint64_t mapped, returned;
    heap_stats(&mapped, &returned);
    kprintf("%lu KiB of RAM free\n", pmm_free_frames() * 4);
    kprintf("Heap: %lu KiB mapped, %lu pages given back, %lu TLB shootdowns\n",
            mapped / 1024, returned, tlb_shootdown_count());
    uint64_t areas, pages, whole;
    vmalloc_stats(&areas, &pages, &whole);
    kprintf("Big allocations: %lu single pages, %lu vmalloc areas of %lu pages in all\n",
            whole, areas, pages);
    if (swap_enabled()) {
        struct swap_stats s;
        swap_get_stats(&s);
        kprintf("Swap: %lu of %lu KiB in use (%s)\n", s.used * 4, s.slots * 4, swap_path());
    }
}

/* swapon [PATH [MiB]]: swap to a file (made, or grown, to MiB: 16 if not
   given), or show how swap is doing. */
static void cmd_swapon(int argc, char **argv) {
    if (argc == 1) {
        if (!swap_enabled()) {
            kprintf("Swap is off. Turn it on with: swapon PATH [MiB]\n");
            return;
        }
        struct swap_stats s;
        swap_get_stats(&s);
        kprintf("Swap file %s: %lu of %lu pages in use\n", swap_path(), s.used, s.slots);
        kprintf("  %lu pages written out, %lu read back, %lu writes failed (full); "
                "%lu times memory ran low\n", s.outs, s.ins, s.failed, vm_reclaim_runs());
        return;
    }
    uint32_t mib = 16;
    char path[PATH_MAX];
    if (argc > 3 || (argc == 3 && !parse_number(argv[2], &mib)) || !shell_path(argv[1], path)) {
        shell_usage(argv[0]);
        return;
    }
    int error = swap_enable(path, mib);
    if (error == -EBUSY) shell_error("swapon: swap is on already (%s)\n", swap_path());
    else if (error) shell_error("swapon: cannot use %s (error %d)\n", path, -error);
    else kprintf("Swapping to %s: %u MiB\n", path, mib);
}

static void cmd_lspci(int argc, char **argv) {
    (void)argc; (void)argv;
    pci_list();
}

/* report [FILE]: for finding out why something does not work on this PC. */
static void cmd_report(int argc, char **argv) {
    char path[PATH_MAX];
    if (argc == 1) report_print();
    else if (argc != 2) shell_usage(argv[0]);
    else if (!shell_path(argv[1], path) || !report_save(path)) shell_failed();
}

/* disk [fail DEVICE N]: every block device, its size and error counts.
   "fail" makes the device's next N transfers fail, to try the error
   handling (item 41): retries, the message, read-only after too many. */
static void cmd_disk(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "fail") == 0) {
        struct blockdev *d = blockdev_find(argv[2]);
        uint32_t n;
        if (d == NULL || d->parent || !parse_number(argv[3], &n)) {
            shell_error("disk: no such whole disk, or a bad count\n");
            return;
        }
        __atomic_store_n(&d->fail_next, n, __ATOMIC_RELAXED);
        kprintf("The next %u transfers on %s will fail.\n", n, d->name);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    blockdev_list();
}

/* sector [DEVICE] N: show sector N, 16 bytes per line in hex, then the
   same bytes as text. The device is ata0 if not named. */
static struct blockdev *device_and_number(int argc, char **argv, int *next, uint32_t *n) {
    struct blockdev *d = NULL;
    int i = 1;
    if (argc > 2 && (d = blockdev_find(argv[1])) != NULL) i = 2;
    else d = blockdev_find("ata0");
    if (argc <= i || !parse_number(argv[i], n)) return NULL;
    *next = i + 1;
    return d;
}

static void cmd_sector(int argc, char **argv) {
    uint32_t lba;
    int next;
    struct blockdev *d = device_and_number(argc, argv, &next, &lba);
    if (d == NULL || next != argc) {
        shell_usage(argv[0]);
        return;
    }
    uint8_t data[SECTOR_SIZE];
    if (!blockdev_read(d, lba, 1, data)) {
        shell_error("Could not read sector %u of %s\n", lba, d->name);
        return;
    }
    for (int row = 0; row < SECTOR_SIZE; row += 16) {
        kprintf("%03x: ", row);
        for (int i = 0; i < 16; i++) kprintf("%02x ", data[row + i]);
        for (int i = 0; i < 16; i++) {
            char c = data[row + i];
            kprintf("%c", (c >= ' ' && c <= '~') ? c : '.');
        }
        kprintf("\n");
    }
}

/* write [DEVICE] N TEXT: put some text at the start of a sector, and
   zeros after it. */
static void cmd_write(int argc, char **argv) {
    uint32_t lba;
    int next;
    struct blockdev *d = device_and_number(argc, argv, &next, &lba);
    if (d == NULL || next >= argc) {
        shell_usage(argv[0]);
        return;
    }
    char text[LINE_MAX];
    shell_join(argc, argv, next, text, sizeof(text));
    uint8_t data[SECTOR_SIZE] = {0};
    for (int i = 0; text[i] != '\0' && i < SECTOR_SIZE; i++) data[i] = text[i];
    if (blockdev_write_raw(d, lba, 1, data)) kprintf("Wrote sector %u of %s\n", lba, d->name);
    else shell_error("Could not write sector %u of %s\n", lba, d->name);
}

/* mount [[-w|-r] SOURCE PATH [TYPE]]: list the mounts, or mount a device (or
   tmpfs, proc or dev) at PATH. -w: to change what is on it, though it is not
   marked as inos's; -r: only to read, though it is. */
static void cmd_mount(int argc, char **argv) {
    int flags = 0;
    if (argc > 1 && argv[1][0] == '-') {
        flags = strcmp(argv[1], "-w") == 0 ? MOUNT_WRITE : strcmp(argv[1], "-r") == 0 ? MOUNT_READ_ONLY : -1;
        if (flags < 0 || argc < 4) {
            shell_usage(argv[0]);
            return;
        }
        argc--;                                 /* argv[0] is only for shell_usage */
        argv++;
    }
    if (argc == 1) {
        vfs_list_mounts();
        return;
    }
    if (argc != 3 && argc != 4) {
        shell_usage(argv[0]);
        return;
    }
    char path[PATH_MAX];
    if (!shell_path(argv[2], path)) return;
    int error = storage_mount(argv[1], path, argc == 4 ? argv[3] : NULL, flags);
    if (error == -ENODEV) shell_error("mount: no such device: %s (see disk)\n", argv[1]);
    else if (error == -EINVAL) shell_error("mount: %s holds no file system I know, or %s is not a good place\n", argv[1], path);
    else if (error == -EBUSY) shell_error("mount: %s is mounted already, or something is mounted at %s\n", argv[1], path);
    else if (error == -EROFS) shell_error("mount: INOS can only read what %s holds: leave out -w\n", argv[1]);
    else if (error) shell_error("mount: error %d\n", -error);
    else kprintf("Mounted %s at %s\n", argv[1], path);
}

static void cmd_umount(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    char path[PATH_MAX];
    if (!shell_path(argv[1], path)) return;
    int error = storage_unmount(path);
    if (error == -EBUSY) shell_error("umount: %s is in use (open files, programs, or a mount inside it)\n", path);
    else if (error) shell_error("umount: nothing is mounted at %s\n", path);
    else kprintf("Unmounted %s\n", path);
}

static void cmd_sync(int argc, char **argv) {
    (void)argc; (void)argv;
    storage_sync();
}

static void cmd_ps(int argc, char **argv) {
    (void)argc; (void)argv;
    thread_list();
}

/* A slow job for a background thread: count the primes below 3000000. */
static void count_primes(void *arg) {
    (void)arg;
    uint64_t start = timer_ticks();
    uint32_t count = 0;
    for (uint32_t n = 2; n < 3000000; n++) {
        bool prime = true;
        for (uint32_t d = 2; d * d <= n; d++) {
            if (n % d == 0) { prime = false; break; }
        }
        if (prime) count++;
    }
    uint64_t took = timer_ticks() - start;
    kprintf("\n[primes] %u primes below 3000000, took %lu.%02lu s\n", count, took / 100, took % 100);
}

static void cmd_spawn(int argc, char **argv) {
    (void)argc; (void)argv;
    int id = thread_create("primes", count_primes, NULL);
    if (id >= 0) kprintf("Started thread %d\n", id);
    else shell_error("Out of memory\n");
}

static void cmd_sleep(int argc, char **argv) {
    uint32_t seconds;
    if (argc != 2 || !parse_number(argv[1], &seconds)) {
        shell_usage(argv[0]);
        return;
    }
    thread_sleep(seconds * 1000);
}

/* The race demo: two threads add 1 to the same counter many times. */
#define RACE_ROUNDS 20000000
static volatile uint64_t race_counter;
static int race_finished;
static bool race_use_lock;
static struct lock race_lock;      /* protects race_counter      */
static struct lock finish_lock;    /* protects race_finished     */

static void race_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < RACE_ROUNDS; i++) {
        if (race_use_lock) lock_acquire(&race_lock);
        uint64_t value = race_counter;   /* 1. read   */
        value = value + 1;               /* 2. change */
        for (volatile int j = 0; j < 5; j++) { }   /* pretend the change takes some work */
        race_counter = value;            /* 3. write  */
        if (race_use_lock) lock_release(&race_lock);
    }
    lock_acquire(&finish_lock);
    bool last_one = ++race_finished == 2;
    lock_release(&finish_lock);
    if (last_one) {
        kprintf("\n[race] counter = %lu, expected %u%s\n", race_counter, 2 * RACE_ROUNDS,
                race_counter == 2 * RACE_ROUNDS ? " (correct)" : " (updates were lost!)");
    }
}

static void cmd_race(int argc, char **argv) {
    bool use_lock = argc == 2 && strcmp(argv[1], "lock") == 0;
    race_counter = 0;
    race_finished = 0;
    race_use_lock = use_lock;
    thread_create("race", race_worker, NULL);
    thread_create("race", race_worker, NULL);
    kprintf("Two threads are each adding 1 to a counter %u times%s.\n",
            RACE_ROUNDS, use_lock ? ", with a lock" : "");
}

/* The exported variables as "NAME=value" lines, for new programs. The shell
   fills it in before each line's commands start, for they may run at once. */
static char env_text[ENV_MAX];
static size_t env_used;

static void add_exported(const char *name, const char *value, bool exported) {
    size_t n = strlen(name), v = strlen(value);
    if (!exported || env_used + n + v + 3 > sizeof(env_text)) return;
    memcpy(env_text + env_used, name, n);
    env_text[env_used + n] = '=';
    memcpy(env_text + env_used + n + 1, value, v);
    env_used += n + v + 1;
    env_text[env_used++] = '\n';
    env_text[env_used] = '\0';
}

void shell_save_environment(void) {
    env_used = 0;
    env_text[0] = '\0';
    var_each(add_exported);
}

/* A name with no '/' in it, such as "cat", means a program in /bin. */
static bool program_path(const char *name, char *path) {
    bool has_slash = false;
    for (const char *p = name; *p; p++) if (*p == '/') has_slash = true;
    if (has_slash) return shell_path(name, path);
    if (strlen(name) + 6 > PATH_MAX) {
        shell_error("%s: the name is too long\n", name);
        return false;
    }
    memcpy(path, "/bin/", 5);
    memcpy(path + 5, name, strlen(name) + 1);
    return true;
}

/* A program's ends of the pipes, given to it before it first runs. */
struct pipe_ends {
    struct pipe *in, *out;          /* NULL: keep the shell's own */
};

static bool give_pipe_ends(struct thread *t, void *arg) {
    const struct pipe_ends *e = arg;
    if (e->in && !syscall_give_pipe(t, STDIN, e->in, false)) return false;
    if (e->out && !syscall_give_pipe(t, STDOUT, e->out, true)) return false;
    return true;
}

/* Load a program from the disk and run it in user mode. argv[1] is its
   path; the words after it are its arguments. If `wait` is true, wait
   until it ends (Ctrl+C stops it), and add its CPU time to `times` unless
   that is NULL; otherwise it runs in the background. */
static void run_program(int argc, char **argv, bool wait, struct cpu_times *times) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    char path[PATH_MAX];
    if (!program_path(argv[1], path)) return;
    char args[ARGS_MAX];
    shell_join(argc, argv, 2, args, sizeof(args));

    struct vfs_node file;
    struct program_app app;                     /* an app has its limits here too */
    if (!manifest_find_program(path, &file, &app) || file.is_directory) {
        shell_error("No such program: %s\n", path);
        return;
    }
    /* Where its standard input and output go. In a pipeline a program run
       with "run" gets the pipes themselves. Otherwise it prints as the
       shell does, so "> file" catches it; one run with "start" prints on
       the screen and reads nothing. */
    /* If the program crashes, exit() never runs and the code stays 139:
       Unix shells report a crash as 128 + 11, the number of SIGSEGV. */
    int exit_code = 139;
    struct pipe_ends ends = { NULL, NULL };
    struct program_io io = { NULL, NULL, 0, false, env_text, wait ? &exit_code : NULL, NULL, NULL, times };
    if (wait) {
        io.prints_for = thread_current();
        shell_pipes(&ends.in, &ends.out);
        if (ends.in || ends.out) {
            io.setup = give_pipe_ends;
            io.setup_arg = &ends;
        }
        if (ends.in == NULL) io.keyboard = !shell_given_input(&io.input, &io.input_length);
    }
    int id = user_run_program(file.name, &file, &app, args, shell_cwd(), &io);
    if (wait) shell_close_input();               /* only the program reads the pipe now */
    if (id < 0) {
        shell_error("Could not start %s\n", path);
        return;
    }
    if (!wait) {
        kprintf("Started %s as thread %d\n", file.name, id);
        return;
    }
    /* Wait for it without using the CPU, checking for Ctrl+C every 20 ms.
       The program may be reading the keyboard itself, so the shell must
       not take keys: shell_interrupted only looks at a flag. */
    /* Ctrl+C sends SIGINT to it and everything it started: that ends
       them, unless a program has a handler for it. The shell has no other
       way to get control back, so the fourth Ctrl+C sends SIGKILL, which
       no handler can stop. Either way wait until it is gone: on another
       CPU it may still run for a moment (until its next interrupt), and
       it could still write exit_code. */
    int interrupts = 0;
    while (thread_exists(id)) {
        if (shell_interrupted()) {
            interrupts++;
            if (interrupts == 3) kprintf_error("(Ctrl+C once more kills %s)\n", file.name);
            thread_signal_group(id, interrupts < 4 ? SIGINT : SIGKILL);
            shell_drop_keys();                   /* the ^C is in the key buffer too */
        }
        thread_sleep(20);
    }
    if (exit_code != 0) shell_exit_status(exit_code);
}

void shell_run_program(int argc, char **argv) {
    run_program(argc, argv, true, NULL);
}

/* time run PROGRAM [ARGS]: how long it took, and the CPU time it and the
   programs it started used, in user mode and in the kernel. */
static void print_seconds(const char *label, uint64_t tsc) {
    uint64_t us = tsc_to_us(tsc);
    kprintf("%s %lu.%03lus\n", label, us / 1000000, us / 1000 % 1000);
}

static void cmd_time(int argc, char **argv) {
    if (argc < 3 || (strcmp(argv[1], "run") != 0)) {
        shell_usage(argv[0]);
        return;
    }
    struct cpu_times *c = kmalloc(sizeof(*c));
    if (c == NULL) {
        shell_error("time: out of memory\n");
        return;
    }
    memset(c, 0, sizeof(*c));
    c->refs = 1;                                /* ours */
    uint64_t start = tsc_now();
    run_program(argc - 1, argv + 1, true, c);
    uint64_t real = tsc_now() - start;
    uint64_t run = __atomic_load_n(&c->run_tsc, __ATOMIC_ACQUIRE);
    uint64_t sys = __atomic_load_n(&c->sys_tsc, __ATOMIC_ACQUIRE);
    int programs = __atomic_load_n(&c->programs, __ATOMIC_ACQUIRE);
    cpu_times_put(c);
    print_seconds("real", real);
    print_seconds("user", run > sys ? run - sys : 0);
    print_seconds("sys ", sys);
    kprintf("(%d program%s ended)\n", programs, programs == 1 ? "" : "s");
}

static void cmd_run(int argc, char **argv) {
    run_program(argc, argv, true, NULL);
}

/* login [USER]: run /bin/login, which asks for a password and starts the
   user's shell as them (item 71). When it ends, this root console is back. */
static void cmd_login(int argc, char **argv) {
    char *args[3] = { "run", "login", argc > 1 ? argv[1] : NULL };
    if (argc > 2) {
        shell_usage(argv[0]);
        return;
    }
    run_program(argc > 1 ? 3 : 2, args, true, NULL);
}

static void cmd_start(int argc, char **argv) {
    run_program(argc, argv, false, NULL);
}

/* kill ID, or kill -SIGNAL ID: SIGKILL (9) by default, as before. */
static void cmd_kill(int argc, char **argv) {
    uint32_t id, sig = SIGKILL;
    bool numbered = argc == 3 && argv[1][0] == '-' && parse_number(argv[1] + 1, &sig);
    if ((argc != 2 && !numbered) || !parse_number(argv[argc - 1], &id) || sig == 0 || sig >= 32) {
        shell_usage(argv[0]);
        return;
    }
    if (!thread_signal((int)id, (int)sig)) {
        shell_error("kill: no user program is running as thread %u\n", id);
    }
}

static void cmd_cpus(int argc, char **argv) {
    (void)argc; (void)argv;
    cpu_list();
}

/* The mutex demo (step 36): four threads read the same file from the
   disk over and over, so they keep wanting the file system at once. */
#define READER_ROUNDS 100
static void reader(void *arg) {
    (void)arg;
    uint64_t start = timer_ticks();
    for (int i = 0; i < READER_ROUNDS; i++) {
        struct vfs_node file;
        if (!vfs_find("/bin/cat", &file)) return;
        kfree(vfs_read_file(&file));
    }
    uint64_t took = timer_ticks() - start;
    kprintf("[reader] thread %d read /bin/cat %d times in %lu.%02lu s\n",
            thread_current()->id, READER_ROUNDS, took / 100, took % 100);
}

static void cmd_readers(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < 4; i++) thread_create("reader", reader, NULL);
}

/* locks [reset]: how often each named spinlock and mutex was taken, how
   often someone had to wait for it, and for how long. */
static void cmd_locks(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "reset") == 0) {
        locks_reset();
        kprintf("Lock statistics reset.\n");
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    locks_list();
}

static void cmd_irqs(int argc, char **argv) {
    uint32_t irq, cpu;
    if (argc == 1) {
        irq_list();
        return;
    }
    if (argc != 3 || !parse_number(argv[1], &irq) || !parse_number(argv[2], &cpu)) {
        shell_usage(argv[0]);
        return;
    }
    if (!irq_route(irq, cpu)) {
        shell_error("irqs: cannot send IRQ %u to CPU %u\n", irq, cpu);
        return;
    }
    kprintf("IRQ %u now goes to CPU %u\n", irq, cpu);
}

/* msi [CPU]: raise the edu card's MSI once on every CPU in turn, or send
   it to one CPU (step 42). */
static void cmd_msi(int argc, char **argv) {
    if (!edu_present()) {
        shell_error("msi: no edu card (QEMU needs -device edu)\n");
        return;
    }
    uint32_t cpu;
    if (argc == 2 && parse_number(argv[1], &cpu)) {
        if (!edu_route(cpu)) {
            shell_error("msi: there is no CPU %u\n", cpu);
            return;
        }
        kprintf("The MSI now goes to CPU %u\n", cpu);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    int keep = edu_target();
    for (int i = 0; i < cpu_count; i++) {
        if (!cpus[i].online) continue;
        edu_route(i);
        int got = edu_raise();
        if (got < 0) kprintf("  sent to CPU %d: no interrupt came\n", i);
        else kprintf("  sent to CPU %d: handled on CPU %d\n", i, got);
    }
    edu_route(keep);
    for (int i = 0; i < cpu_count; i++) {
        kprintf("  CPU %d has handled %lu MSIs\n", i, edu_count(i));
    }
}

/* queues [QUEUE CPU]: raise each e1000e queue's MSI-X interrupt, or send
   one queue's interrupt to another CPU (step 42). */
static void cmd_queues(int argc, char **argv) {
    if (!msix_present()) {
        shell_error("queues: no e1000e card with MSI-X\n");
        return;
    }
    uint32_t queue, cpu;
    if (argc == 3 && parse_number(argv[1], &queue) && parse_number(argv[2], &cpu)) {
        if (!msix_route(queue, cpu)) {
            shell_error("queues: cannot send queue %u to CPU %u\n", queue, cpu);
            return;
        }
        kprintf("Queue %u (%s) now interrupts CPU %u\n", queue, msix_queue_name(queue), cpu);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    for (int q = 0; q < MSIX_QUEUES; q++) {
        int got = msix_raise(q);
        kprintf("  queue %d  vector %d  sent to CPU %d  ", q, MSIX_VECTOR_FIRST + q, msix_target(q));
        if (got < 0) kprintf("no interrupt came");
        else kprintf("handled on CPU %d", got);
        kprintf("  (%s, %lu so far)\n", msix_queue_name(q), msix_count(q));
    }
}

/* irqbalance [on|off]: show the interrupt balancer, or switch it (step 43). */
static void cmd_irqbalance(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        balance_set(strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    balance_show();
}

/* The heap demo (step 38): a big allocation makes the heap grow; freeing
   it makes the heap shrink, which needs a TLB shootdown. */
static void cmd_heapdemo(int argc, char **argv) {
    (void)argc; (void)argv;
    char *big = kmalloc(2 * 1024 * 1024);
    if (big == NULL) {
        shell_error("heapdemo: out of memory\n");
        return;
    }
    memset(big, 1, 2 * 1024 * 1024);
    cmd_mem(0, NULL);
    kfree(big);
    kprintf("Freed 2 MiB.\n");
    cmd_mem(0, NULL);
}

/* The TLB demo (step 38): show a stale TLB entry on another CPU. */
#define DEMO_ADDRESS TLB_DEMO_PAGE      /* an unused kernel address */
static void read_demo_byte(void *arg) {
    *(char *)arg = *(volatile char *)DEMO_ADDRESS;
}

static void cmd_tlbdemo(int argc, char **argv) {
    (void)argc; (void)argv;
    int other = -1;
    uint64_t flags = interrupts_off();
    for (int i = 0; i < cpu_count; i++) {
        if (cpus[i].online && &cpus[i] != cpu_current()) { other = i; break; }
    }
    int me = cpu_current()->index;
    interrupts_restore(flags);
    if (other < 0) {
        shell_error("tlbdemo: needs a second CPU\n");
        return;
    }
    uint64_t a = pmm_alloc_page(), b = pmm_alloc_page();
    memset(phys_to_virt(a), 'A', PAGE_SIZE);
    memset(phys_to_virt(b), 'B', PAGE_SIZE);
    char seen;

    vmm_map(DEMO_ADDRESS, a, PTE_WRITABLE | PTE_NO_EXECUTE);
    smp_call(other, read_demo_byte, &seen);
    kprintf("1. The address points at page A. CPU %d reads: %c\n", other, seen);

    vmm_map(DEMO_ADDRESS, b, PTE_WRITABLE | PTE_NO_EXECUTE);   /* invlpg on this CPU only */
    smp_call(me, read_demo_byte, &seen);
    kprintf("2. Now it points at page B. CPU %d reads: %c\n", me, seen);
    smp_call(other, read_demo_byte, &seen);
    kprintf("   but CPU %d still reads: %c%s\n", other, seen,
            seen == 'A' ? "  (a stale TLB entry!)" : "");

    tlb_shootdown(DEMO_ADDRESS, DEMO_ADDRESS + PAGE_SIZE);
    smp_call(other, read_demo_byte, &seen);
    kprintf("3. After a TLB shootdown, CPU %d reads: %c\n", other, seen);

    vmm_unmap(DEMO_ADDRESS);
    tlb_shootdown(DEMO_ADDRESS, DEMO_ADDRESS + PAGE_SIZE);
    pmm_free_page(a);
    pmm_free_page(b);
}

/* overflow: a kernel thread that calls itself until its stack runs out
   (step 40). Each call keeps 1 KiB of local data, so a 16 KiB stack lasts
   about 15 calls. No printing inside: the thread must not die while it
   holds the console lock. */
static volatile int deepest;

static int recurse(int depth) {
    char data[1024];
    data[0] = (char)depth;
    /* Tell the compiler the array's address is used: it must keep all of it. */
    __asm__ volatile ("" : : "r"(data) : "memory");
    deepest = depth;
    if (depth == 1000000) return 0;         /* never reached: the stack runs out first */
    return recurse(depth + 1) + data[0];    /* work after the call: no tail call */
}

/* The same with one frame that is bigger than a guard page, of which only the
   far end is used: past the guard, in the stack of another thread, if the
   compiler did not touch every page on the way (-fstack-clash-protection). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wframe-larger-than"
static __attribute__((noinline)) void big_frame(void) {
    char data[KSTACK_SIZE + PAGE_SIZE / 2];
    __asm__ volatile ("" : : "r"(data) : "memory");
    data[0] = 1;
    __asm__ volatile ("" : : "r"(data) : "memory");
    deepest = 1;
}
#pragma clang diagnostic pop

static void overflow_thread(void *arg) {
    if (arg) big_frame();
    else recurse(1);
}

static void cmd_overflow(int argc, char **argv) {
    bool big = argc == 2 && strcmp(argv[1], "big") == 0;
    if (argc != 1 && !big) {
        shell_usage(argv[0]);
        return;
    }
    deepest = 0;
    int id = thread_create("overflow", overflow_thread, big ? (void *)1 : NULL);
    if (id < 0) return;
    if (big) kprintf("Started thread %d, with a frame bigger than its stack...\n", id);
    else kprintf("Started thread %d, which calls itself forever...\n", id);
    thread_sleep(500);
    if (!big) kprintf("It got %d calls deep before its stack ran out.\n", deepest);
    else if (deepest == 0) kprintf("It ended at the guard page.\n");
    else shell_error("overflow: it stepped over the guard page\n");
}

/* smash NAME: a kernel thread with a classic buffer overflow (step 40).
   It copies NAME into a 16-byte array without checking the length. A long
   NAME runs past the array, over the canary, towards the return address. */
static char smash_text[LINE_MAX];

__attribute__((no_sanitize("undefined")))      /* its bug is there on purpose */
static void greet_thread(void *arg) {
    const char *text = arg;
    char name[16];
    int i = 0;
    while (text[i] != '\0') {          /* bug: no check that it fits in name */
        name[i] = text[i];
        i++;
    }
    name[i] = '\0';
    kprintf("Hello, %s!\n", name);
}                                       /* the canary check runs here */

/* canary: every thread's canary. A real kernel keeps them secret; we show
   them to see that each thread has its own (step 40). */
static void cmd_canary(int argc, char **argv) {
    (void)argc;
    (void)argv;
    thread_list_canaries();
}

static void cmd_smash(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    size_t length = strlen(argv[1]);
    if (length >= sizeof(smash_text)) length = sizeof(smash_text) - 1;
    memcpy(smash_text, argv[1], length);
    smash_text[length] = '\0';
    kprintf("Copying %lu bytes into a 16-byte array...\n", length + 1);
    thread_create("greet", greet_thread, smash_text);
    thread_sleep(200);
}

/* aslr [on|off]: show or switch stack randomisation (step 41), and say
   where the kernel itself is (KASLR, item 75). The kernel shell is the
   machine's root console, so it may see that; programs cannot. */
static void cmd_aslr(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        user_set_aslr(strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("ASLR: %s\n", user_aslr() ? "on, each program gets its stack at a random place"
                                       : "off, every program gets the same stack");
    uint64_t slide = vmm_kernel_slide();
    kprintf("KASLR: the kernel is at %p, ", (void *)vmm_kernel_base());
    if (slide) kprintf("%lu KiB above where it was linked\n", slide / 1024);
    else shell_error("where it was linked: not moved (kaslr: no in limine.conf?)\n");
}

/* watchdog [on|off|test]: the lockup detector (nmi.c). */
static void cmd_watchdog(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "test") == 0) {
        if (cpu_count < 2) {
            shell_error("watchdog: the test needs a second CPU\n");
            return;
        }
        kprintf("A thread spins with interrupts off for 1.5 seconds...\n");
        if (watchdog_test()) kprintf("The watchdog reported it.\n");
        else shell_error("watchdog: it was not reported\n");
        return;
    }
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        watchdog_enable(strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("Lockup watchdog: %s\n", watchdog_enabled()
            ? "on, reports a CPU with interrupts off for over a second" : "off");
}

/* ulimit [-v KiB|unlimited]: the address-space limit (RLIMIT_AS) of
   programs started from now on. mmap and brk past it fail with ENOMEM. */
static void cmd_ulimit(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "-v") == 0) {
        uint32_t kib;
        if (strcmp(argv[2], "unlimited") == 0) {
            user_set_memory_limit(RLIM_INFINITY);
        } else if (parse_number(argv[2], &kib) && kib > 0) {
            user_set_memory_limit((uint64_t)kib * 1024);
        } else {
            shell_usage(argv[0]);
            return;
        }
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    uint64_t limit = user_memory_limit();
    if (limit == RLIM_INFINITY) kprintf("Programs' memory: unlimited\n");
    else kprintf("Programs' memory: at most %lu KiB of address space each\n", limit / 1024);
}

/* protect [on|off]: show SMEP and SMAP, or switch them on every CPU (step 39). */
static void cmd_protect(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        protect_set(strcmp(argv[1], "on") == 0);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    protect_status();
}

/* tlb: what the TLB code has done (step 44). */
static void cmd_tlb(int argc, char **argv) {
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    tlb_stats();
    kprintf("Kernel TLB shootdowns (step 38): %lu\n", tlb_shootdown_count());
}

/* nmi [hang | nested [unsafe]]: send every other CPU an NMI and show
   where it was, or test an NMI arriving during an NMI (step 45). */
static void cmd_nmi(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "nested") == 0) {
        bool unsafe = argc == 3 && strcmp(argv[2], "unsafe") == 0;
        if (argc > 3 || (argc == 3 && !unsafe)) {
            shell_usage(argv[0]);
            return;
        }
        nmi_nested_test(!unsafe);
        return;
    }
    bool hang = argc == 2 && strcmp(argv[1], "hang") == 0;
    if (argc > 2 || (argc == 2 && !hang)) {
        shell_usage(argv[0]);
        return;
    }
    if (hang && cpu_count < 2) {
        shell_error("nmi: hang needs a second CPU\n");
        return;
    }
    nmi_report_all(hang);
}

/* panic KIND: a bug on purpose that the kernel cannot survive (panic_test.c). */
static void cmd_panic(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    if (!panic_test(argv[1])) shell_error("panic: KIND is %s\n", panic_test_kinds);
    else shell_error("panic: still here\n");
}

/* traps [step]: count the NMIs, debug exceptions and machine checks each
   CPU has taken; with step, single-step one instruction first (step 45). */
static void cmd_traps(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "step") == 0) {
        /* Set the trap flag (bit 8 of RFLAGS): after the next instruction,
           the CPU raises a debug exception. The handler clears it again. */
        __asm__ volatile ("pushfq; orq $0x100, (%%rsp); popfq; nop" : : : "memory");
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    traps_report();
}

/* cpuid: what the CPU can do, and what of that inos uses (cpu_features.h). */
static void cmd_cpuid(int argc, char **argv) {
    if (argc != 1) shell_usage(argv[0]);
    else cpu_features_list();
}

/* fsgsbase [on|off]: show or switch the FSGSBASE instructions (step 45). */
static void set_fsgsbase(void *on) {
    fsgsbase_init_cpu(on != NULL);
}

static void cmd_fsgsbase(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        void *on = strcmp(argv[1], "on") == 0 ? (void *)1 : NULL;
        set_fsgsbase(on);                   /* this CPU ... */
        smp_call_others(set_fsgsbase, on);  /* ... and the others */
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("FSGSBASE: %s\n", fsgsbase_on ? "on: programs can use rdgsbase, wrgsbase, rdfsbase and wrfsbase"
                                            : "off (or not supported): those instructions fault");
}

static void cmd_acpi(int argc, char **argv) {
    (void)argv;
    if (argc != 1) {
        shell_usage("acpi");
        return;
    }
    acpi_events_list();
}

/* serial [test]: what came in on COM1, or check its receive interrupt
   in the UART's loopback mode. */
static void cmd_serial(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "test") == 0) {
        int got = serial_loopback_test();
        kprintf("serial: %d of 16 bytes came back through IRQ 4\n", got);
        if (got != 16) shell_failed();
        return;
    }
    if (argc != 1) {
        shell_usage("serial");
        return;
    }
    serial_list();
}

/* usb: the USB controller and devices (item 52). */
static void cmd_usb(int argc, char **argv) {
    (void)argv;
    if (argc != 1) {
        shell_usage("usb");
        return;
    }
    usb_list();
}

/* "00:1f.2", as lspci and drivers print it. */
static struct device_guard *parse_device(const char *s) {
    uint32_t part[3] = { 0 };
    static const char after[3] = { ':', '.', '\0' };
    for (int i = 0; i < 3; i++) {
        int digits = 0;
        for (; digits < 2; s++, digits++) {
            char c = *s;
            if (c >= '0' && c <= '9') part[i] = part[i] * 16 + (uint32_t)(c - '0');
            else if (c >= 'a' && c <= 'f') part[i] = part[i] * 16 + (uint32_t)(c - 'a' + 10);
            else break;
        }
        if (digits == 0 || *s != after[i]) return NULL;
        if (i < 2) s++;
    }
    return guard_at((uint8_t)part[0], (uint8_t)part[1], (uint8_t)part[2]);
}

/* drivers: the devices that drivers use, and what they did wrong (devguard.h). */
static void cmd_drivers(int argc, char **argv) {
    if (argc == 1) {
        guard_list();
    } else if (argc == 3 && strcmp(argv[1], "cut") == 0) {
        struct device_guard *g = parse_device(argv[2]);
        if (g) guard_cut(g, "somebody asked for it");
        else shell_error("drivers: no driver uses %s\n", argv[2]);
    } else if (argc == 2 && strcmp(argv[1], "known") == 0) {
        driver_list();
    } else {
        shell_usage("drivers");
    }
}

/* Does the edu card get through to `there`? It copies what it can reach of
   `given` into itself, and from itself to `there`. */
static bool card_writes(uint64_t given, uint64_t there, uint8_t value) {
    memset(phys_to_virt(given), value, 64);
    memset(phys_to_virt(there), 0, 64);
    if (!edu_dma(given, 64, false) || !edu_dma(there, 64, true)) return false;
    return memcmp(phys_to_virt(given), phys_to_virt(there), 64) == 0;
}

/* And can it read `there`? */
static bool card_reads(uint64_t given, uint64_t there, uint8_t value) {
    memset(phys_to_virt(there), value, 64);
    memset(phys_to_virt(given), 0, 64);
    if (!edu_dma(given, 64, false) || !edu_dma(there, 64, false) || !edu_dma(given, 64, true)) return false;
    return memcmp(phys_to_virt(given), phys_to_virt(there), 64) == 0;
}

/* iommu test: have the edu card copy to and from memory that it was given, was
   not given, was only given to read, and was given for a while. */
static void test_iommu(void) {
    struct device_guard *g = edu_guard();
    if (g == NULL) {
        kprintf("This needs the edu card (QEMU: -device edu).\n");
        return;
    }
    if (guard_is_cut(g)) {
        kprintf("The edu card is cut off (see drivers).\n");
        return;
    }
    uint64_t given, other = pmm_alloc_page();
    if (other == 0 || dma_alloc(g, 1, PAGE_SIZE, &given) == NULL) {
        if (other) pmm_free_page(other);
        kprintf("Out of memory.\n");
        return;
    }
    /* Its owner keeps it from programs (vmm_map_user). */
    bool right = pmm_owner(given) == PAGE_DMA && card_writes(given, given + 2048, 1) && card_reads(given, given + 2048, 2);
    bool closed = !card_writes(given, other, 3) && !card_reads(given, other, 4);
    bool opened = false, only_reads = false, closed_again = false;
    if (dma_allow(g, other, PAGE_SIZE, false)) {
        only_reads = card_reads(given, other, 5) && !card_writes(given, other, 6);
        if (dma_allow(g, other, PAGE_SIZE, true)) {
            opened = card_writes(given, other, 7);
            dma_forbid(g, other, PAGE_SIZE);
        }
        dma_forbid(g, other, PAGE_SIZE);
        dma_flush(g);
        closed_again = !card_writes(given, other, 8) && !card_reads(given, other, 9);
    }
    dma_free(g, given, 1);
    pmm_free_page(other);
    kprintf("The edu card reaches what it was given: %s\n", right && opened ? "yes" : "NO");
    kprintf("It is kept from other memory: %s; from writing what it may read: %s; from what was taken back: %s\n",
            closed ? "yes" : "NO", only_reads ? "yes" : "NO", closed_again ? "yes" : "NO");
    bool good = right && opened && ((closed && only_reads && closed_again) || !iommu_on());
    kprintf("%s: %s.\n", iommu_on() ? "With an IOMMU" : "Without an IOMMU", good ? "as it should be" : "WRONG");
}

/* iommu: which memory each device can reach (iommu.h). */
static void cmd_iommu(int argc, char **argv) {
    if (argc == 1) iommu_list();
    else if (argc == 2 && strcmp(argv[1], "test") == 0) test_iommu();
    else shell_usage("iommu");
}

/* sound: the sound card, and what it has played (item 53). */
static void cmd_sound(int argc, char **argv) {
    (void)argv;
    if (argc != 1) {
        shell_usage("sound");
        return;
    }
    sound_list();
}

/* A command that is the program of the same name, /bin/COMMAND. */
void shell_run_same(int argc, char **argv) {
    char *args[8] = { "run" };
    if (argc > 7) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 0; i < argc; i++) args[i + 1] = argv[i];
    shell_run_program(argc + 1, args);
}

/* service ...: /bin/service, which asks init. */
static void cmd_service(int argc, char **argv) {
    shell_run_same(argc, argv);
}

/* module ...: /bin/module, which asks the kernel. */
static void cmd_module(int argc, char **argv) {
    shell_run_same(argc, argv);
}

void shell_recovery_help(void) {
    kprintf("\nRecovery mode: root's shell, with no desktop.\n\n"
            "  desktop                    start the desktop (again)\n"
            "  service                    what runs in the background, and what failed\n"
            "  run passwd NAME            give NAME a new password\n"
            "  rm /home/NAME/.theme       forget NAME's colours; .desktop: their other\n"
            "                             settings; .startup: the programs they start with\n"
            "  edit /etc/services         what runs in the background; /etc/startup: what\n"
            "                             starts with everyone's desktop\n"
            "  cat /proc/volumes          the disks, and where they are mounted\n"
            "  reboot, shutdown           restart, or switch off\n\n"
            "Page Up shows the kernel's messages. recovery shows this again.\n");
}

static void cmd_recovery(int argc, char **argv) {
    (void)argc; (void)argv;
    shell_recovery_help();
}

static void cmd_reboot(int argc, char **argv) {
    (void)argc; (void)argv;
    init_power(true);                           /* the programs end first */
    power_reboot();                             /* syncs the disks first */
}

/* suspend [SECONDS]: sleep until a key is pressed, or for so long. */
static void cmd_suspend(int argc, char **argv) {
    int seconds = 0;
    if (argc > 2 || (argc == 2 && (!shell_parse_int(argv[1], &seconds) || seconds < 1))) {
        shell_usage(argv[0]);
        return;
    }
    if (suspend((uint64_t)seconds * 1000) < 0) shell_error("suspend: a program could not be stopped\n");
}

static void cmd_shutdown(int argc, char **argv) {
    (void)argc; (void)argv;
    init_power(false);                          /* the programs end first */
    power_off();                                /* the write-back cache, and clean marks, then off */
    shell_error("shutdown: ACPI did not switch the machine off\n");
}

static void cmd_random(int argc, char **argv) {
    (void)argc; (void)argv;
    random_list();
}

const struct command system_commands[] = {
    { "echo",   "echo TEXT...",      "print TEXT (echo TEXT > FILE saves it)", NEEDS_NOTHING, cmd_echo },
    { "date",   "date",              "show the date and time (from the CMOS clock)", NEEDS_NOTHING, cmd_date },
    { "whoami", "whoami",            "show which user you are",                  NEEDS_NOTHING, cmd_whoami },
    { "uptime", "uptime",            "how long since the kernel started",        NEEDS_NOTHING, cmd_uptime },
    { "mem",    "mem",               "how much RAM is free",                     NEEDS_NOTHING, cmd_mem },
    { "lspci",  "lspci",             "list the PCI devices",                     NEEDS_NOTHING, cmd_lspci },
    { "report", "report [FILE]",     "all about this PC, and the messages since the start: to read, or in a file", NEEDS_NOTHING, cmd_report },
    { "drivers", "drivers [known|cut BB:DD.F]", "the devices that drivers use, and what they did wrong", NEEDS_NOTHING, cmd_drivers },
    { "iommu",  "iommu [test]",      "how much memory each device can reach, or try to break out", NEEDS_NOTHING, cmd_iommu },
    { "random", "random",            "where the random numbers come from",       NEEDS_NOTHING, cmd_random },
    { "serial", "serial [test]",     "bytes typed on the serial port, or test its receive interrupt", NEEDS_NOTHING, cmd_serial },
    { "usb",    "usb",               "the USB controller, its devices, and their drivers", NEEDS_NOTHING, cmd_usb },
    { "sound",  "sound",             "the sound card, and what it has played (write a WAV file to /dev/audio)", NEEDS_NOTHING, cmd_sound },
    { "acpi",   "acpi",              "how many ACPI events (SCIs, power button presses) came", NEEDS_NOTHING, cmd_acpi },
    { "disk",   "disk [fail DEV N]", "list the disks and partitions, or make N transfers fail", NEEDS_DISK, cmd_disk },
    { "mount",  "mount [[-w|-r] SRC PATH [TYPE]]", "list mounts, or mount a disk, tmpfs, proc or dev at PATH", NEEDS_NOTHING, cmd_mount },
    { "umount", "umount PATH",       "unmount the file system at PATH",          NEEDS_NOTHING, cmd_umount },
    { "sync",   "sync",              "put every change on the disks now",        NEEDS_NOTHING, cmd_sync },
    { "sector", "sector [DEV] N",    "show sector N of a disk (ata0)",           NEEDS_DISK,    cmd_sector },
    { "write",  "write [DEV] N TEXT", "put TEXT in sector N of a disk (careful!)", NEEDS_DISK,  cmd_write },
    { "ps",     "ps",                "list the threads",                         NEEDS_NOTHING, cmd_ps },
    { "spawn",  "spawn",             "count primes in a background thread",      NEEDS_NOTHING, cmd_spawn },
    { "sleep",  "sleep N",           "wait N seconds",                           NEEDS_NOTHING, cmd_sleep },
    { "race",   "race [lock]",       "show a race between two threads",          NEEDS_NOTHING, cmd_race },
    { "run",    "run PROGRAM [ARGS]", "run a program and wait (Ctrl+C stops it)", NEEDS_FILES | READS_INPUT,  cmd_run },
    { "time",   "time run PROGRAM [ARGS]", "run a program and show its real, user and kernel time", NEEDS_FILES | READS_INPUT, cmd_time },
    { "login",  "login [USER]",      "log in as a user: their password, then their shell", NEEDS_FILES | READS_INPUT, cmd_login },
    { "start",  "start PROGRAM [ARGS]", "run a program in the background",       NEEDS_FILES,   cmd_start },
    { "kill",   "kill [-SIGNAL] ID", "send a signal (9: stop) to the program running as thread ID", NEEDS_NOTHING, cmd_kill },
    { "cpus",   "cpus",              "list the processors",                      NEEDS_NOTHING, cmd_cpus },
    { "readers", "readers",          "four threads read a file at once",         NEEDS_FILES,   cmd_readers },
    { "locks",  "locks [reset]",     "how often each lock was taken and waited for", NEEDS_NOTHING, cmd_locks },
    { "irqs",   "irqs [IRQ CPU]",    "show IRQs, or send IRQ to another CPU",    NEEDS_NOTHING, cmd_irqs },
    { "heapdemo", "heapdemo",        "grow and shrink the heap",                 NEEDS_NOTHING, cmd_heapdemo },
    { "tlbdemo", "tlbdemo",          "show a stale TLB entry on another CPU",    NEEDS_NOTHING, cmd_tlbdemo },
    { "overflow", "overflow [big]",  "overflow a kernel thread's stack",         NEEDS_NOTHING, cmd_overflow },
    { "smash",  "smash NAME",        "overflow a buffer on a kernel stack",      NEEDS_NOTHING, cmd_smash },
    { "canary", "canary",            "show each thread's stack canary",          NEEDS_NOTHING, cmd_canary },
    { "aslr",   "aslr [on|off]",     "show or switch stack randomisation",       NEEDS_NOTHING, cmd_aslr },
    { "watchdog", "watchdog [on|off|test]", "the lockup detector: CPUs with interrupts off too long", NEEDS_NOTHING, cmd_watchdog },
    { "swapon", "swapon [PATH [MiB]]", "swap to a file when RAM runs low, or show how swap is doing", NEEDS_NOTHING, cmd_swapon },
    { "ulimit", "ulimit [-v KiB|unlimited]", "limit the memory of programs started from now on", NEEDS_NOTHING, cmd_ulimit },
    { "msi",    "msi [CPU]",         "raise the edu card's MSI on each CPU",     NEEDS_NOTHING, cmd_msi },
    { "queues", "queues [QUEUE CPU]", "raise the network card's MSI-X interrupts", NEEDS_NOTHING, cmd_queues },
    { "irqbalance", "irqbalance [on|off]", "spread interrupts over the CPUs",    NEEDS_NOTHING, cmd_irqbalance },
    { "tlb",    "tlb",               "show PCID and TLB flush counts",           NEEDS_NOTHING, cmd_tlb },
    { "nmi",    "nmi [hang | nested [unsafe]]", "ask every CPU what it is doing, by NMI", NEEDS_NOTHING, cmd_nmi },
    { "panic",  "panic KIND",        "stop the whole machine with a bug on purpose (a test)", NEEDS_NOTHING, cmd_panic },
    { "traps",  "traps [step]",      "count NMIs, debug exceptions, machine checks", NEEDS_NOTHING, cmd_traps },
    { "cpuid",  "cpuid",             "what the CPU can do, and what of it is on", NEEDS_NOTHING, cmd_cpuid },
    { "fsgsbase", "fsgsbase [on|off]", "show or switch the FSGSBASE instructions", NEEDS_NOTHING, cmd_fsgsbase },
    { "protect", "protect [on|off]", "show or switch SMEP and SMAP",             NEEDS_NOTHING, cmd_protect },
    { "service", "service [start NAME [ARGUMENT] | stop NAME | restart NAME]", "list the services init runs, or start and stop one", NEEDS_FILES | READS_INPUT, cmd_service },
    { "module", "module [load NAME|FILE | unload NAME]", "list the kernel's modules, or add and take out one", NEEDS_FILES | READS_INPUT, cmd_module },
    { "recovery", "recovery",        "how to repair a machine whose desktop does not start", NEEDS_NOTHING, cmd_recovery },
    { "reboot", "reboot",            "restart the computer",                     NEEDS_NOTHING, cmd_reboot },
    { "suspend", "suspend [SECONDS]", "sleep until a key is pressed, or for so long", NEEDS_NOTHING, cmd_suspend },
    { "shutdown", "shutdown",        "switch the computer off (ACPI)",           NEEDS_NOTHING, cmd_shutdown },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
