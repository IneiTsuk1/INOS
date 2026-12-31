#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "vdata.h"
#include "limine.h"
#include "print.h"
#include "serial.h"
#include "console.h"
#include "gfx.h"
#include "mouse.h"
#include "gdt.h"
#include "kstack.h"
#include "idt.h"
#include "memory.h"
#include "pmm.h"
#include "vmm.h"
#include "random.h"
#include "refclock.h"
#include "power.h"
#include "fpu.h"
#include "sound.h"
#include "usb.h"
#include "heap.h"
#include "string.h"
#include "irq.h"
#include "timer.h"
#include "keyboard.h"
#include "shell.h"
#include "init.h"
#include "devguard.h"
#include "devices.h"
#include "iommu.h"
#include "ksyms.h"
#include "module.h"
#include "syscall.h"
#include "pci.h"
#include "storage.h"
#include "blockdev.h"
#include "report.h"
#include "vfs.h"
#include "thread.h"
#include "cpu.h"
#include "cpu_features.h"
#include "cpupower.h"
#include "cmdline.h"
#include "protect.h"
#include "canary.h"
#include "driver.h"
#include "netdev.h"
#include "net.h"
#include "dhcp.h"
#include "dns.h"
#include "udp.h"
#include "balance.h"
#include "lapic.h"
#include "tlb.h"
#include "nmi.h"
#include "panic.h"

/* ---- Requests to the bootloader ---------------------------------------- */

/* Which version of the Limine protocol we speak. */
__attribute__((used, section(".limine_requests")))
static volatile uint64_t limine_base_revision[] = LIMINE_BASE_REVISION(6);

/* Ask Limine for a framebuffer: memory we can draw pixels into. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_framebuffer_request framebuffer_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
};

/* Ask for the memory map: which physical memory is free to use. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0,
};

/* Ask where the higher half direct map (HHDM) starts. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0,
};

/* Ask for the kernel's ELF file itself: its symbol table names the
   functions the profiler finds (ksyms.c). */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_file_request executable_file_request = {
    .id = LIMINE_EXECUTABLE_FILE_REQUEST_ID,
    .revision = 0,
};

/* Ask where in physical memory Limine loaded the kernel. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_executable_address_request kernel_address_request = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID,
    .revision = 0,
};

/* Markers so Limine can find all our requests quickly. */
__attribute__((used, section(".limine_requests_start")))
static volatile uint64_t limine_requests_start_marker[] = LIMINE_REQUESTS_START_MARKER;

__attribute__((used, section(".limine_requests_end")))
static volatile uint64_t limine_requests_end_marker[] = LIMINE_REQUESTS_END_MARKER;

uint64_t hhdm_offset;

/* ---- Helpers ------------------------------------------------------------ */

/* Stop the CPU forever. "hlt" sleeps until an interrupt; the loop sends it
   back to sleep if one ever arrives. The messages say why: show them, if
   the boot was a quiet one. */
__attribute__((noreturn)) static void halt(void) {
    console_take_over();
    for (;;) {
        __asm__ volatile ("hlt");
    }
}

/* A readable name for each kind of memory map entry. */
static const char *memmap_type_name(uint64_t type) {
    switch (type) {
    case LIMINE_MEMMAP_USABLE:                 return "Usable";
    case LIMINE_MEMMAP_RESERVED:               return "Reserved";
    case LIMINE_MEMMAP_ACPI_RECLAIMABLE:       return "ACPI reclaimable";
    case LIMINE_MEMMAP_ACPI_NVS:               return "ACPI NVS";
    case LIMINE_MEMMAP_BAD_MEMORY:             return "Bad memory";
    case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE: return "Bootloader reclaimable";
    case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES: return "Kernel and modules";
    case LIMINE_MEMMAP_FRAMEBUFFER:            return "Framebuffer";
    case LIMINE_MEMMAP_RESERVED_MAPPED:        return "Reserved (mapped)";
    default:                                   return "Other";
    }
}

static void show_memory_map(struct limine_memmap_response *memmap) {
    uint64_t usable = 0;
    kprintf("\nMemory map (%lu entries):\n", memmap->entry_count);
    for (uint64_t i = 0; i < memmap->entry_count; i++) {
        struct limine_memmap_entry *e = memmap->entries[i];
        kprintf("  %016lx - %016lx  %8lu KiB  %s\n",
                e->base, e->base + e->length, e->length / 1024, memmap_type_name(e->type));
        if (e->type == LIMINE_MEMMAP_USABLE) usable += e->length;
    }
    kprintf("Usable RAM: %lu MiB\n\n", usable / (1024 * 1024));
}

/* ---- Entry point -------------------------------------------------------- */

__attribute__((noreturn)) static void kmain_continue(void);

/* No canary check in kmain: it starts before canary_init has set one up,
   and it never returns, so a check would never run anyway (step 40). */
__attribute__((no_stack_protector)) void kmain(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        halt();
    }

    cpu_features_init();                    /* what the CPU can do: cpu_has */
    const char *canary_source = canary_init();   /* a random stack canary (step 40) */
    random_init();                          /* before anything takes a random number */
    serial_init();
    kprintf("Hello from my kernel!\n");
    kprintf("Stack canaries: one per thread, picked at random by %s.\n", canary_source);
    kprintf("kmain is at %p\n", (void *)kmain);

    if (framebuffer_request.response == NULL ||
        framebuffer_request.response->framebuffer_count < 1) {
        halt();
    }

    struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
    bool selftest = cmdline_has("selftest");
    bool recovery = cmdline_has("recovery") || cmdline_has("text");
    bool to_desktop = !selftest && !recovery;
    /* "verbose": show the messages until the desktop is there. On a PC that
       never ran inos, they say how far it got. */
    bool quiet = to_desktop && !cmdline_has("verbose");
    console_init(fb, quiet);                /* keep the messages, and show a picture */
    gfx_init(fb);                           /* graphics can take the screen over (step 52) */

    if (quiet) gfx_boot_splash();

    kprintf("Welcome to My OS!\n\n");
    kprintf("Screen: %lu x %lu pixels\n", fb->width, fb->height);
    kprintf("Text:   %lu columns x %lu rows\n", fb->width / 16, fb->height / 16);

    gdt_load(&cpus[0]);                     /* cpus[0] is the CPU we boot on */
    cpu_init_bsp();                         /* ... and GS points at it */
    kprintf("GDT loaded.\n");

    idt_init();
    kprintf("IDT loaded.\n");

    protect_init_cpu();                     /* SMEP and SMAP (step 39) */
    kprintf("SMEP %s, SMAP %s.\n", cpu_on.smep ? "on" : "not supported",
            cpu_on.smap ? "on" : "not supported");
    fsgsbase_init_cpu(true);                /* rdgsbase and friends, if the CPU has them (step 45) */
    syscall_init_cpu();                     /* the syscall instruction, beside int 0x80 */
    kprintf("FSGSBASE %s.\n", fsgsbase_on ? "on" : "not supported");
    mce_init_cpu();                         /* machine checks on (step 45) */

    if (memmap_request.response == NULL || hhdm_request.response == NULL) {
        panic("Limine did not give us a memory map");
    }
    show_memory_map(memmap_request.response);
    hhdm_offset = hhdm_request.response->offset;
    kprintf("HHDM starts at %p\n", (void *)hhdm_offset);

    pmm_init(memmap_request.response);

    if (kernel_address_request.response == NULL) {
        panic("Limine did not tell us where the kernel is");
    }

    uint64_t before = pmm_free_frames();
    vmm_init(memmap_request.response, kernel_address_request.response);
    kprintf("Page tables used %lu frames\n", before - pmm_free_frames());
    kprintf("KASLR: kernel at %p, moved %lu KiB from its link address\n",
            (void *)vmm_kernel_base(), vmm_kernel_slide() / 1024);
    tlb_init_cpu();                         /* global kernel pages, and PCIDs (step 44) */
    fpu_init_cpu();                         /* SSE for programs, saved lazily (item 66) */
    if (!vmm_init_pat_cpu()) kprintf("PAT: not supported by this CPU\n");
    else if (gfx_write_combining()) kprintf("Framebuffer: write-combining\n");
    kprintf("TLB: kernel pages are global; PCIDs %s\n",
            tlb_have_pcid() ? "on" : "not supported by this CPU");

    /* From here on, on a stack of our own, with a guard page below it: Limine's
       has none. */
    void *stack = kstack_main();
    if (stack == NULL || !gdt_guard_stacks(&cpus[0])) {
        panic("Out of memory for the kernel's stacks");
    }
    kstack_run_on((uint8_t *)stack + KSTACK_MAIN_SIZE, kmain_continue);
}

/* The rest of kmain. No canary check, for the same reasons. */
__attribute__((noreturn, no_stack_protector)) static void kmain_continue(void) {
    struct limine_framebuffer *fb = framebuffer_request.response->framebuffers[0];
    bool selftest = cmdline_has("selftest");
    bool recovery = cmdline_has("recovery") || cmdline_has("text");
    bool to_desktop = !selftest && !recovery;
    kprintf("Stacks: %d KiB for this one, %d KiB for a thread's, each with a guard page\n",
            KSTACK_MAIN_SIZE / 1024, KSTACK_SIZE / 1024);

    heap_init();
    if (executable_file_request.response && executable_file_request.response->executable_file) {
        struct limine_file *f = executable_file_request.response->executable_file;
        kprintf("ksyms: %d kernel functions named\n",
                ksyms_init(f->address, f->size, kernel_address_request.response->virtual_base));
    }

    irq_init();
    timer_init(100);                        /* 100 ticks per second */
    __asm__ volatile ("sti");               /* let interrupts in */
    kprintf("Timer started at 100 Hz.\n");
    refclock_init();                        /* the HPET or the ACPI PM timer, to measure against */
    random_gather();                        /* strong random numbers, also without RDRAND */
    lapic_timer_init();                     /* this CPU's own timer, measured against that */
    timer_check();                          /* does the PIT tick? */
    vdata_init();                           /* the time page programs read the clocks from */
    if (!mouse_init((int)fb->width, (int)fb->height)) kprintf("No PS/2 mouse answered.\n");   /* step 53 */
    else if (mouse_absolute()) kprintf("Mouse ready (QEMU's absolute pointer).\n");
    else kprintf("Mouse ready.\n");
    keyboard_init();
    serial_input_init();                    /* typing on COM1 works like the keyboard (item 51) */
    kprintf("Keyboard ready.\n");

    idle_init();                            /* hlt or mwait in the idle loop */
    threads_init();                         /* kmain becomes thread 0 */
    smp_init();                             /* wake the other CPUs: they run threads too */
    cpupower_init();                        /* how fast they all run */

    kprintf("PCI: found %d devices (type lspci to list them)\n", pci_scan());
    guard_init();                           /* cuts off devices that go wrong */
    iommu_init();                           /* before any driver: a device reaches only what it is given */
    driver_init();                          /* driver_table.c has the drivers */
    if (!driver_start(DRIVER_OTHER)) kprintf("edu: no card (add -device edu to QEMU for the MSI demo)\n");
    if (cmdline_has("nogpu")) kprintf("gfx: no graphics card is used, as asked\n");
    else if (!driver_start(DRIVER_DISPLAY)) kprintf("gfx: no graphics card that inos knows: the CPU copies every picture\n");
    bool have_card = driver_start(DRIVER_NETWORK) > 0;      /* send and receive frames (step 46) */
    if (!have_card) kprintf("net: no network card that inos knows\n");
    net_init();                             /* and to ourselves, without a card too */
    udp_echo_init();                        /* answer on UDP port 7 */
    if (have_card) {
        char m[18];
        kprintf("net: %s, MAC %s, link %s\n", netdev_model(), mac_text(net.mac, m),
                netdev_link_up() ? "up" : "down");
        if (!dhcp_configure()) kprintf("dhcp: using the built-in address\n");   /* step 48 */
    }
    if (driver_start(DRIVER_SOUND)) sound_init();   /* Intel HD Audio, for /dev/audio (item 53) */
    balance_init();                         /* after every interrupt source (step 43) */

    /* Disks, their partitions, and the file systems on them (storage.c). */
    bool have_disk = storage_init();
    if (driver_start(DRIVER_USB) == 0) usb_say_missing();   /* USB keyboards, mice and sticks (item 52) */
    bool have_files = storage_mount_boot(usb_look_again);
    if (blockdev_count() > 0) have_disk = true;     /* a stick, or the copy in memory */
    devices_init();
    usb_watch();                            /* and those that are plugged in later */
    if (!power_init()) kprintf("ACPI: no power button events\n");   /* after storage: a press syncs */
    /* A fixed address instead of DHCP's, if /etc/network says so (item 59). */
    if (have_files) net_load_config();
    if (have_card) dhcp_init();             /* renews the lease in time */
    /* Tell user programs where the DNS server is (step 51). */
    if (have_files && dns_save_config()) kprintf("dns: wrote /etc/resolv.conf\n");

    if (have_files && !recovery) module_load_boot();    /* what /etc/modules names, if it is signed */

    /* For somebody who looks at why it does not work on this PC. Once now, in case
       that what follows never ends, and once with what the programs said. */
    bool report = have_files && cmdline_has("report");
    if (report) report_save(REPORT_FILE);

    /* From here on programs run the machine, starting with init. This
       shell stays on the serial port, and on the screen in recovery mode. */
    bool have_init = have_files && init_start(to_desktop);
    if (selftest) shell_selftest(have_disk, have_files);
    if (have_files && !have_init) kprintf("init: could not start /bin/init\n");
    /* The login screen is what people meet first. Without files there are no
       programs, and the messages say what went wrong with the disk: show
       those instead. */
    if (to_desktop && have_init && init_wait_desktop(15000)) {
        kprintf("Login screen started.\n");
        console_new_page();                 /* the messages stay a scroll away */
    } else if (to_desktop) {
        kprintf("No desktop: %s.\n", have_files ? "the session manager did not start"
                                                : "there is no root file system");
        console_pause(false);
        shell_recovery_help();
    } else if (recovery) {
        shell_recovery_help();
    }
    if (report && report_save(REPORT_FILE)) kprintf("report: this PC and its messages are in %s\n", REPORT_FILE);
    shell_run(have_disk, have_files);

    halt();
}
