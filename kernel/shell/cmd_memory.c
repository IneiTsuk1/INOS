/* The shell's commands about memory: what every page is used for, what each
   part of the address space may be, the kernel's stacks and heap, and swap. */
#include "shell.h"
#include "heap.h"
#include "heapdebug.h"
#include "inos/errno.h"
#include "kstack.h"
#include "ksyms.h"
#include "mapping.h"
#include "memory.h"
#include "mmap.h"
#include "path.h"
#include "pmm.h"
#include "print.h"
#include "shm.h"
#include "string.h"
#include "swap.h"
#include "thread.h"
#include "timer.h"
#include "tlb.h"
#include "user.h"
#include "vmm.h"

/* ---- pmm ------------------------------------------------------------------- */

static void show_blocks(void) {
    struct pmm_stats st;
    pmm_get_stats(&st);
    kprintf("%lu of %lu frames free (%lu MiB); %lu reserved; tables %lu KiB\n",
            st.free_frames, st.total_frames, st.free_frames / 256, st.reserved_frames,
            (st.metadata_bytes + 1023) / 1024);
    kprintf("order  block      free blocks\n");
    for (int o = 0; o <= MAX_ORDER; o++) {
        uint64_t kib = 4ull << o;
        kprintf("%5d  %5lu %s  %lu\n", o, kib >= 1024 ? kib / 1024 : kib, kib >= 1024 ? "MiB" : "KiB",
                st.blocks[o]);
    }
    kprintf("in the CPUs' page caches: %lu pages\n", st.cached);
}

static void show_owners(void) {
    struct pmm_stats st;
    pmm_get_stats(&st);
    for (int o = 0; o < PAGE_OWNERS; o++) {
        kprintf("%8lu KiB  %s\n", st.owned[o] * 4, pmm_owner_name(o));
    }
    kprintf("%8lu KiB  in all\n", st.total_frames * 4);
}

/* Do the counts of each owner's frames agree with the frames themselves? They
   change while we count, so a difference counts only if it stays. */
static bool owners_agree(void) {
    for (int tries = 0; tries < 20; tries++) {
        struct pmm_stats before, after;
        uint64_t counted[PAGE_OWNERS];
        pmm_get_stats(&before);
        pmm_count_owners(counted);
        pmm_get_stats(&after);
        bool same = true;
        for (int o = 0; o < PAGE_OWNERS; o++) {
            if (counted[o] != before.owned[o] || before.owned[o] != after.owned[o]) same = false;
        }
        if (same) return true;
        thread_sleep(50);
    }
    return false;
}

static bool passed;

static void check(bool ok, const char *what) {
    kprintf("  %s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) passed = false;
}

/* More others than 16 bits can count: the frame must stay until the last. */
#define MANY 70000

static void test_owners(void) {
    kprintf("The complaints about bad frees below are part of the test.\n");
    check(owners_agree(), "every frame is counted for its owner");
    uint64_t page = pmm_alloc_page_for(PAGE_USER);
    if (page == 0) {
        check(false, "a page to try with");
        return;
    }
    check(pmm_owner(page) == PAGE_USER, "a new page has the owner asked for");
    pmm_set_owner(page, 1, PAGE_SHARED);
    check(pmm_owner(page) == PAGE_SHARED, "it can change");
    pmm_page_share(page);
    pmm_free_page(page);
    check(pmm_owner(page) == PAGE_SHARED, "a page that is shared cannot be freed");
    pmm_page_put(page);
    for (int i = 0; i < MANY; i++) pmm_page_share(page);
    check(pmm_page_shared(page), "70000 others can share a page");
    for (int i = 0; i < MANY; i++) pmm_page_put(page);
    check(!pmm_page_shared(page) && pmm_owner(page) == PAGE_SHARED, "and it is still there when they are gone");
    pmm_page_put(page);
    /* (Someone may have it again already, but not as shared memory: nothing
       that runs now makes any.) */
    check(pmm_owner(page) != PAGE_SHARED, "the last one frees it");
    check(pmm_owner(vmm_translate((uint64_t)test_owners)) == PAGE_RESERVED, "the kernel's own pages are reserved");
    check(owners_agree(), "the counts still agree");
}

/* pmm [owners|test] */
static void cmd_pmm(int argc, char **argv) {
    if (argc == 1) {
        show_blocks();
    } else if (argc == 2 && strcmp(argv[1], "owners") == 0) {
        show_owners();
    } else if (argc == 2 && strcmp(argv[1], "test") == 0) {
        passed = true;
        test_owners();
        if (!passed) shell_error("pmm: a check failed\n");
    } else {
        shell_usage(argv[0]);
    }
}

/* ---- mappings ---------------------------------------------------------------- */

static void show_policy(void) {
    struct mapping_region r;
    kprintf("from              to                may be\n");
    for (int i = 0; mapping_region(i, &r); i++) {
        kprintf("%016lx  %016lx  %s%s%s  %s\n", r.start, r.end, "read",
                r.write ? r.execute ? ", write or execute" : ", write" : r.execute ? ", execute" : "",
                r.user ? " (programs)" : "", r.name);
    }
}

static bool audit(void) {
    struct vmm_audit a;
    vmm_audit(&a);
    kprintf("The kernel has %lu pages mapped: %lu writable, %lu executable, %lu against the policy\n",
            a.pages, a.writable, a.executable, a.bad);
    if (a.bad) kprintf("The first is at %p (%s)\n", (void *)a.bad_address, mapping_name(a.bad_address));
    return a.bad == 0;
}

static uint64_t pages_against_policy(void) {
    struct vmm_audit a;
    vmm_audit(&a);
    return a.bad;
}

/* Is the page at `virt` refused with these flags? Nothing is there before, nor after. */
static bool refuses(uint64_t virt, uint64_t page, uint64_t flags) {
    if (!vmm_map(virt, page, flags)) return true;
    vmm_unmap(virt);
    return false;
}

static bool refuses_user(uint64_t space, uint64_t virt, uint64_t page, uint64_t flags) {
    if (!vmm_map_user(space, virt, page, flags)) return true;
    vmm_unmap_user(space, virt);
    return false;
}

static void test_mappings(void) {
    const uint64_t rw = PTE_WRITABLE | PTE_NO_EXECUTE;
    uint64_t page = pmm_alloc_page_for(PAGE_USER), space = vmm_create_address_space();
    if (page == 0 || space == 0) {
        check(false, "a page and an address space to try with");
        if (page) pmm_free_page(page);
        if (space) vmm_free_address_space(space);
        return;
    }
    kprintf("The refusals below are part of the test.\n");
    uint64_t demo = TLB_DEMO_PAGE, code = USER_CODE_START, heap = USER_HEAP_START, stack = USER_STACK_TOP - PAGE_SIZE;
    check(!refuses(demo, page, rw), "the kernel may map data");
    check(refuses(demo, page, PTE_WRITABLE), "but not writable and executable");
    check(refuses(demo, page, 0), "nor executable, outside its code");
    check(refuses(demo, page, rw | PTE_USER), "nor for programs, in its own half");
    check(refuses(demo + PAGE_SIZE, page, rw), "nor outside the areas it has");
    check(refuses(KSTACK_AREA, page, rw), "nor over a stack's guard page");
    check(refuses(heap, page, rw), "nor in the programs' half");
    check(!refuses_user(space, code, page, PTE_USER), "a program may have code");
    check(!refuses_user(space, code, page, PTE_USER | rw), "and data");
    check(refuses_user(space, code, page, PTE_USER | PTE_WRITABLE), "but not both in one page");
    check(refuses_user(space, heap, page, PTE_USER), "nor code in its heap");
    check(refuses_user(space, stack, page, PTE_USER), "nor on its stack");
    check(refuses_user(space, MMAP_BASE, page, PTE_USER | PTE_SHARED), "nor in shared memory");
    check(refuses_user(space, INOS_VDATA_ADDRESS, page, PTE_USER | rw), "nor may it write to the time page");
    check(refuses_user(space, demo, page, PTE_USER | rw), "nor have anything in the kernel's half");
    check(refuses_user(space, heap, space, PTE_USER | rw), "nor a page table");
    check(refuses_user(space, heap, vmm_translate((uint64_t)test_mappings) & ~0xFFFull, PTE_USER | PTE_NO_EXECUTE),
          "nor the kernel's code, even to read");
    check(vmm_map_user(space, code, page, PTE_USER) && !vmm_protect_user(space, code, PTE_USER | rw),
          "what is executable cannot become writable");
    vmm_unmap_user(space, code);
    check(vmm_map_user(space, code, page, PTE_USER | rw) && !vmm_protect_user(space, code, PTE_USER),
          "what is writable cannot become executable");
    vmm_unmap_user(space, code);
    vmm_free_address_space(space);
    /* A module's code that can be written in the direct map is found, and
       protecting it is what helps. */
    uint64_t bad = pages_against_policy();
    pmm_set_owner(page, 1, PAGE_MODULE);
    check(pages_against_policy() == bad + 1, "a module's code that can be written elsewhere is noticed");
    check(vmm_protect_module_page(page, true) && pages_against_policy() == bad, "and can be protected there");
    vmm_protect_module_page(page, false);
    *(volatile uint64_t *)phys_to_virt(page) = 1;
    check(pmm_owner(page) == PAGE_KERNEL, "until the module is gone");
    pmm_free_page(page);
    uint64_t here = (uint64_t)test_mappings & ~0xFFFull;
    check(!mapping_allow_modules(here, here + PAGE_SIZE), "modules get no addresses that the kernel uses");
}

/* mappings [check|test] */
static void cmd_mappings(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "check") != 0 && strcmp(argv[1], "test") != 0)) {
        shell_usage(argv[0]);
        return;
    }
    passed = true;
    if (argc == 1) show_policy();
    else if (strcmp(argv[1], "test") == 0) test_mappings();
    if (!audit() || !passed) shell_error("mappings: a check failed\n");
}

/* ---- stacks ------------------------------------------------------------------- */

static void cmd_stacks(int argc, char **argv) {
    (void)argc; (void)argv;
    struct kstack_info s;
    for (int i = 0; i <= KSTACK_COUNT; i++) {
        if (kstack_info(i, &s)) kprintf("%6lu of %5lu bytes  %s\n", s.deepest, s.size, s.name);
    }
    int count;
    uint64_t deepest;
    char name[16];
    kstack_stats(&count, &deepest, name);
    kprintf("%d stacks, each with a guard page. A thread's never used more than %lu of its %d bytes (%s)\n", count,
            deepest, KSTACK_SIZE, name);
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
    if (argc > 3 || (argc == 3 && !shell_parse_number(argv[2], &mib)) || !shell_path(argv[1], path)) {
        shell_usage(argv[0]);
        return;
    }
    int error = swap_enable(path, mib);
    if (error == -EBUSY) shell_error("swapon: swap is on already (%s)\n", swap_path());
    else if (error) shell_error("swapon: cannot use %s (error %d)\n", path, -error);
    else kprintf("Swapping to %s: %u MiB\n", path, mib);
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

/* tlb: what the TLB code has done (step 44). */
static void cmd_tlb(int argc, char **argv) {
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    tlb_stats();
    kprintf("Kernel TLB shootdowns (step 38): %lu\n", tlb_shootdown_count());
}

/* loader [lazy|eager]: read programs' pages as they are touched (lazy,
   the default), or all of them when they start (eager), to compare. */
static void cmd_loader(int argc, char **argv) {
    if (argc == 2 && (strcmp(argv[1], "lazy") == 0 || strcmp(argv[1], "eager") == 0)) {
        vm_set_lazy_loading(argv[1][0] == 'l');
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    kprintf("Programs are loaded %s.\n", vm_lazy_loading()
            ? "lazily: each page is read from the file when first touched"
            : "eagerly: every page is read when the program starts");
}

/* hugepages [never|madvise|always]: when programs' anonymous memory may
   use 2 MiB pages (madvise: only where they ask, the default). */
static void cmd_hugepages(int argc, char **argv) {
    static const char *names[] = { "never", "madvise", "always" };
    if (argc == 2) {
        int mode = -1;
        for (int i = 0; i < 3; i++) if (strcmp(argv[1], names[i]) == 0) mode = i;
        if (mode < 0) {
            shell_usage(argv[0]);
            return;
        }
        vm_set_huge_mode((enum huge_mode)mode);
    } else if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    static const char *what[] = {
        "never: programs get 4 KiB pages only",
        "madvise: 2 MiB pages where a program asks (MAP_HUGETLB, MADV_HUGEPAGE)",
        "always: 2 MiB pages wherever a whole 2 MiB of anonymous memory is touched",
    };
    kprintf("Huge pages: %s\n", what[vm_huge_mode()]);
}

/* shm: the shared memory objects, and files mapped MAP_SHARED. */
static void cmd_shm(int argc, char **argv) {
    (void)argc; (void)argv;
    shm_list();
}

/* slabs [on|off]: list the slab caches, or switch them. */
static void cmd_slabs(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "flush") == 0) {
        slab_flush();
        kprintf("Every CPU's spare objects went back; empty pages went back to the PMM.\n");
        return;
    }
    if (argc == 2 && (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "off") == 0)) {
        slab_enable(argv[1][1] == 'n');
        kprintf("Slab caches %s.\n", argv[1]);
        return;
    }
    if (argc != 1) {
        shell_usage(argv[0]);
        return;
    }
    slab_list();
}

#define HEAP_SITES 256

/* `heap mark` notes the number the next allocation gets: `heap leaks` lists
   those from then on that are still there. */
static uint64_t heap_mark;

static void heap_show(void) {
    kprintf("Heap errors found: %lu\n", heap_error_count());
    kprintf("First-fit heap: %lu requests since boot%s\n", heap_alloc_count(),
            slab_enabled() ? " (the slab caches and vmalloc serve kmalloc)" : "");
    if (!heapdebug_on) {
        kprintf("Debug mode: off (boot with heapdebug on the kernel's command line)\n");
        return;
    }
    struct heapdebug_stats s;
    heapdebug_get_stats(&s);
    kprintf("Debug mode: on, %lu KiB of records\n", s.record_pages * 4);
    kprintf("  In use:     %lu allocations, %lu KiB (at most %lu KiB)\n", s.live,
            s.live_bytes / 1024, s.peak_bytes / 1024);
    kprintf("  Since boot: %lu allocations\n", s.made);
    kprintf("  Quarantine: %lu freed objects, %lu KiB\n", s.quarantined, s.quarantined_bytes / 1024);
}

/* Who made the allocations from number `since` on that are still there. */
static void heap_show_sites(uint64_t since, int most) {
    /* Not from kmalloc: it would be in its own list. */
    static struct heap_site sites[HEAP_SITES];
    static struct mutex sites_mutex;
    mutex_lock(&sites_mutex);
    int n = heapdebug_sites(since, sites, HEAP_SITES);
    kprintf("   count       bytes  oldest  allocated by\n");
    for (int i = 0; i < n && i < most; i++) {
        uint64_t offset;
        const char *name = ksyms_lookup(sites[i].caller - 1, NULL, &offset);
        kprintf("  %6lu  %10lu  %5lus  %s+0x%lx\n", sites[i].count, sites[i].bytes,
                (timer_ticks() - sites[i].oldest_tick) / 100, name ? name : "?",
                name ? offset + 1 : sites[i].caller);
    }
    if (n > most) kprintf("  ... and %d more places\n", n - most);
    mutex_unlock(&sites_mutex);
}

static void cmd_heap(int argc, char **argv) {
    const char *what = argc > 1 ? argv[1] : "";
    int most = 20;
    uint64_t address;
    if (argc == 1) {
        heap_show();
    } else if (argc == 2 && strcmp(what, "check") == 0) {
        uint64_t errors = heap_check();
        if (errors) shell_error("heap: %lu new errors\n", errors);
        else kprintf("The heap is whole%s.\n", heapdebug_on ? ", canaries and quarantine too" : "");
    } else if (argc == 2 && strcmp(what, "test") == 0) {
        if (!heap_selftest()) shell_error("heap: a mistake was not found\n");
    } else if (strcmp(what, "top") != 0 && strcmp(what, "mark") != 0 &&
               strcmp(what, "leaks") != 0 && strcmp(what, "info") != 0) {
        shell_usage(argv[0]);
    } else if (!heapdebug_on) {
        shell_error("heap: %s needs the debug mode: boot with heapdebug\n", what);
    } else if (strcmp(what, "top") == 0 && (argc == 2 ||
               (argc == 3 && shell_parse_int(argv[2], &most) && most > 0))) {
        heap_show_sites(0, most);
    } else if (argc == 2 && strcmp(what, "mark") == 0) {
        struct heapdebug_stats s;
        heapdebug_get_stats(&s);
        heap_mark = s.made;
        kprintf("Marked. heap leaks shows what is allocated from now on and not freed.\n");
    } else if (argc == 2 && strcmp(what, "leaks") == 0) {
        heap_show_sites(heap_mark, HEAP_SITES);
    } else if (argc == 3 && strcmp(what, "info") == 0 && shell_parse_address(argv[2], &address)) {
        if (!heapdebug_describe(address)) shell_error("heap: nothing is known of %p\n", (void *)address);
    } else {
        shell_usage(argv[0]);
    }
}

const struct command memory_commands[] = {
    { "pmm",   "pmm [owners|test]",  "the page allocator: its free blocks by size, or what every page is used for", NEEDS_NOTHING, cmd_pmm },
    { "mappings", "mappings [check|test]", "what each part of the address space may be; check that every page keeps to it", NEEDS_NOTHING, cmd_mappings },
    { "stacks", "stacks",            "the kernel's stacks, and how much of each was ever used", NEEDS_NOTHING, cmd_stacks },
    { "mem",    "mem",               "how much RAM is free",                     NEEDS_NOTHING, cmd_mem },
    { "heapdemo", "heapdemo",        "grow and shrink the heap",                 NEEDS_NOTHING, cmd_heapdemo },
    { "swapon", "swapon [PATH [MiB]]", "swap to a file when RAM runs low, or show how swap is doing", NEEDS_NOTHING, cmd_swapon },
    { "tlb",    "tlb",               "show PCID and TLB flush counts",           NEEDS_NOTHING, cmd_tlb },
    { "shm",    "shm",               "list shared memory objects and shared file mappings", NEEDS_NOTHING, cmd_shm },
    { "hugepages", "hugepages [never|madvise|always]", "when programs get 2 MiB pages", NEEDS_NOTHING, cmd_hugepages },
    { "loader", "loader [lazy|eager]", "load programs page by page as they run, or all at once", NEEDS_NOTHING, cmd_loader },
    { "slabs", "slabs [on|off|flush]", "list the kmalloc slab caches, switch them, or flush them", NEEDS_NOTHING, cmd_slabs },
    { "heap",  "heap [check|top [N]|mark|leaks|info ADDRESS|test]", "find misuse of the kernel heap, and who holds its memory", NEEDS_NOTHING, cmd_heap },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
