/* Commands about the system as a whole: the time, its locks, and switching it off. */
#include "shell.h"
#include "init.h"
#include "lock.h"
#include "power.h"
#include "print.h"
#include "random.h"
#include "rtc.h"
#include "string.h"
#include "suspend.h"
#include "thread.h"
#include "timer.h"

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

static void cmd_sleep(int argc, char **argv) {
    uint32_t seconds;
    if (argc != 2 || !shell_parse_number(argv[1], &seconds)) {
        shell_usage(argv[0]);
        return;
    }
    thread_sleep(seconds * 1000);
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
    { "random", "random",            "where the random numbers come from",       NEEDS_NOTHING, cmd_random },
    { "sleep",  "sleep N",           "wait N seconds",                           NEEDS_NOTHING, cmd_sleep },
    { "locks",  "locks [reset]",     "how often each lock was taken and waited for", NEEDS_NOTHING, cmd_locks },
    { "module", "module [load NAME|FILE | unload NAME]", "list the kernel's modules, or add and take out one", NEEDS_FILES | READS_INPUT, cmd_module },
    { "recovery", "recovery",        "how to repair a machine whose desktop does not start", NEEDS_NOTHING, cmd_recovery },
    { "reboot", "reboot",            "restart the computer",                     NEEDS_NOTHING, cmd_reboot },
    { "suspend", "suspend [SECONDS]", "sleep until a key is pressed, or for so long", NEEDS_NOTHING, cmd_suspend },
    { "shutdown", "shutdown",        "switch the computer off (ACPI)",           NEEDS_NOTHING, cmd_shutdown },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
