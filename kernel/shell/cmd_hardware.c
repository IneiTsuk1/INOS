/* Commands about the machine: its CPUs, clocks, interrupts and devices. */
#include "shell.h"
#include "acpi.h"
#include "balance.h"
#include "cpu.h"
#include "cpu_features.h"
#include "cpupower.h"
#include "devguard.h"
#include "dma.h"
#include "driver.h"
#include "edu.h"
#include "iommu.h"
#include "irq.h"
#include "lapic.h"
#include "memory.h"
#include "msix.h"
#include "nmi.h"
#include "path.h"
#include "pci.h"
#include "pmm.h"
#include "print.h"
#include "refclock.h"
#include "report.h"
#include "serial.h"
#include "smpcall.h"
#include "sound.h"
#include "string.h"
#include "thread.h"
#include "usb.h"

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

static void cmd_cpus(int argc, char **argv) {
    (void)argc; (void)argv;
    cpu_list();
}

static void cmd_irqs(int argc, char **argv) {
    uint32_t irq, cpu;
    if (argc == 1) {
        irq_list();
        return;
    }
    if (argc != 3 || !shell_parse_number(argv[1], &irq) || !shell_parse_number(argv[2], &cpu)) {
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
    if (argc == 2 && shell_parse_number(argv[1], &cpu)) {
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
    if (argc == 3 && shell_parse_number(argv[1], &queue) && shell_parse_number(argv[2], &cpu)) {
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

/* nmi [hang | nested [unsafe]]: send every other CPU an NMI and show
   where it was, or test an NMI arriving during an NMI (step 45). */
static void cmd_nmi(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "nested") == 0) {
        bool unsafe = argc == 3 && strcmp(argv[2], "unsafe") == 0;
        if (argc > 3 || (argc == 3 && !unsafe)) {
            shell_usage(argv[0]);
            return;
        }
        if (!nmi_nested_test(!unsafe)) shell_error("nmi: nested needs a second CPU\n");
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

/* clocks test, on one CPU (this thread is pinned there): sleeps must end
   after their time, and soon after. Measured with the reference clock, not
   the TSC the timer itself goes by. A moment already past when the timer is
   armed counts too: 1 ns. And the time-slice ticks must come at 100 Hz. */
#define TEST_ROUNDS 20
#define TEST_LATE_US 2000       /* the best round of each length: well under a 10 ms tick */

static bool clocks_test_cpu(int cpu) {
    static const uint32_t sleep_us[] = { 0, 200, 1000, 3000, 12000 };
    uint64_t hz = refclock_hz();
    bool ok = cpu_current()->index == cpu;
    uint64_t early = 0, worst = 0, best_worst = 0;
    for (size_t i = 0; i < sizeof(sleep_us) / sizeof(sleep_us[0]); i++) {
        uint64_t best = ~0ull;
        for (int round = 0; round < TEST_ROUNDS; round++) {
            uint64_t start = refclock_read();
            thread_sleep_ns(sleep_us[i] ? sleep_us[i] * 1000ull : 1);
            uint64_t took = (refclock_read() - start) * 1000000 / hz;
            /* The TSC's rate is only measured: allow it 0.1 % and 2 us. */
            if (took + took / 1000 + 2 < sleep_us[i]) early++;
            uint64_t late = took > sleep_us[i] ? took - sleep_us[i] : 0;
            if (late < best) best = late;
            if (late > worst) worst = late;
        }
        if (best > best_worst) best_worst = best;
    }
    struct cpu *c = cpu_current();
    uint64_t ticks = 0;
    /* A busy host can take the CPU away from a virtual machine: try again. */
    for (int i = 0; i < 5 && (ticks < 18 || ticks > 22); i++) {
        uint64_t before = c->timer_ticks, start = refclock_read();
        while (refclock_read() - start < hz / 5) __asm__ volatile ("pause");    /* 200 ms */
        ticks = c->timer_ticks - before;
    }
    ok = ok && early == 0 && best_worst <= TEST_LATE_US && ticks >= 18 && ticks <= 22;
    kprintf("CPU %d: %s: %lu sleeps ended early, late by %lu us at best and %lu us at worst; "
            "%lu ticks in 200 ms\n", cpu, ok ? "ok" : "WRONG", early, best_worst, worst, ticks);
    return ok;
}

/* clocks [test]: the reference clocks found, and the rates measured with
   them; or check every CPU's timer against the reference. */
static void cmd_clocks(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "test") == 0) {
        if (refclock_name() == NULL) {
            shell_error("clocks: no HPET or ACPI PM timer to test against\n");
            return;
        }
        int id = thread_current()->id;
        uint64_t before = thread_get_affinity(id), online = cpus_online_mask();
        bool ok = true;
        lapic_timer_list();
        for (int cpu = 0; cpu < cpu_count; cpu++) {
            if (!(online & (1ull << cpu))) continue;
            if (thread_set_affinity(id, 1ull << cpu) == 0) ok = clocks_test_cpu(cpu) && ok;
            else ok = false;
        }
        thread_set_affinity(id, before);
        if (ok) kprintf("Every timer is right.\n");
        else shell_error("clocks: a timer is wrong\n");
        return;
    }
    if (argc != 1) {
        shell_usage("clocks");
        return;
    }
    refclock_list();
    lapic_timer_list();
}

/* idle [hlt|mwait]: how idle CPUs wait (mwait only if the CPU has it). */
static void cmd_idle(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "hlt") == 0 || strcmp(argv[1], "mwait") == 0)) {
        if (!idle_set_mwait(argv[1][0] == 'm')) {
            shell_error("idle: this CPU has no MONITOR/MWAIT\n");
            return;
        }
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("Idle CPUs wait with %s%s.\n", idle_mwait() ? "mwait" : "hlt",
            idle_have_mwait() ? "" : " (the CPU has no MONITOR/MWAIT)");
}

/* cpupower [performance|balanced|powersave|test]: how fast the CPUs run. */
static void cmd_cpupower(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "test") == 0) {
        if (!cpupower_test_registers()) shell_error("cpupower: that register had something in it\n");
        return;
    }
    if (argc == 2) {
        enum cpupower_mode mode = 0;
        while (mode < CPUPOWER_MODES && strcmp(argv[1], cpupower_mode_name(mode)) != 0) mode++;
        if (mode == CPUPOWER_MODES) shell_usage(argv[0]);
        else if (!cpupower_set_mode(mode)) shell_error("cpupower: the speed cannot be set here (cpupower says why)\n");
        return;
    }
    if (argc != 1) shell_usage(argv[0]);
    else cpupower_show();
}

const struct command hardware_commands[] = {
    { "lspci",  "lspci",             "list the PCI devices",                     NEEDS_NOTHING, cmd_lspci },
    { "report", "report [FILE]",     "all about this PC, and the messages since the start: to read, or in a file", NEEDS_NOTHING, cmd_report },
    { "drivers", "drivers [known|cut BB:DD.F]", "the devices that drivers use, and what they did wrong", NEEDS_NOTHING, cmd_drivers },
    { "iommu",  "iommu [test]",      "how much memory each device can reach, or try to break out", NEEDS_NOTHING, cmd_iommu },
    { "serial", "serial [test]",     "bytes typed on the serial port, or test its receive interrupt", NEEDS_NOTHING, cmd_serial },
    { "usb",    "usb",               "the USB controller, its devices, and their drivers", NEEDS_NOTHING, cmd_usb },
    { "sound",  "sound",             "the sound card, and what it has played (write a WAV file to /dev/audio)", NEEDS_NOTHING, cmd_sound },
    { "acpi",   "acpi",              "how many ACPI events (SCIs, power button presses) came", NEEDS_NOTHING, cmd_acpi },
    { "cpus",   "cpus",              "list the processors",                      NEEDS_NOTHING, cmd_cpus },
    { "irqs",   "irqs [IRQ CPU]",    "show IRQs, or send IRQ to another CPU",    NEEDS_NOTHING, cmd_irqs },
    { "watchdog", "watchdog [on|off|test]", "the lockup detector: CPUs with interrupts off too long", NEEDS_NOTHING, cmd_watchdog },
    { "msi",    "msi [CPU]",         "raise the edu card's MSI on each CPU",     NEEDS_NOTHING, cmd_msi },
    { "queues", "queues [QUEUE CPU]", "raise the network card's MSI-X interrupts", NEEDS_NOTHING, cmd_queues },
    { "irqbalance", "irqbalance [on|off]", "spread interrupts over the CPUs",    NEEDS_NOTHING, cmd_irqbalance },
    { "nmi",    "nmi [hang | nested [unsafe]]", "ask every CPU what it is doing, by NMI", NEEDS_NOTHING, cmd_nmi },
    { "traps",  "traps [step]",      "count NMIs, debug exceptions, machine checks", NEEDS_NOTHING, cmd_traps },
    { "cpuid",  "cpuid",             "what the CPU can do, and what of it is on", NEEDS_NOTHING, cmd_cpuid },
    { "fsgsbase", "fsgsbase [on|off]", "show or switch the FSGSBASE instructions", NEEDS_NOTHING, cmd_fsgsbase },
    { "cpupower", "cpupower [performance|balanced|powersave|test]", "how fast the CPUs run", NEEDS_NOTHING, cmd_cpupower },
    { "idle",   "idle [hlt|mwait]",  "how idle CPUs wait", NEEDS_NOTHING, cmd_idle },
    { "clocks", "clocks [test]",     "the HPET and ACPI PM timer, and the TSC and APIC timer rates measured with them; or test every CPU's timer", NEEDS_NOTHING, cmd_clocks },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
