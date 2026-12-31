/* The shell's commands about memory: what every page is used for, what each
   part of the address space may be, and the kernel's stacks. */
#include "kstack.h"
#include "mapping.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "shell.h"
#include "string.h"
#include "thread.h"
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

const struct command memory_commands[] = {
    { "pmm",   "pmm [owners|test]",  "the page allocator: its free blocks by size, or what every page is used for", NEEDS_NOTHING, cmd_pmm },
    { "mappings", "mappings [check|test]", "what each part of the address space may be; check that every page keeps to it", NEEDS_NOTHING, cmd_mappings },
    { "stacks", "stacks",            "the kernel's stacks, and how much of each was ever used", NEEDS_NOTHING, cmd_stacks },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};
