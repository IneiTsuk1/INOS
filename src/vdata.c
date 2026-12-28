#include "vdata.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "rtc.h"
#include "string.h"
#include "tsc.h"
#include "user.h"
#include "vmm.h"
#include <inos/abi.h>

_Static_assert(INOS_VDATA_ADDRESS == USER_STACK_TOP,
               "the time page is the page just above the highest stack");
_Static_assert(INOS_VDATA_ADDRESS + PAGE_SIZE <= USER_SPACE_END, "and in the lower half");
_Static_assert(sizeof(struct inos_vdata) <= PAGE_SIZE, "it fits in its page");

static uint64_t frame;                  /* 0 until vdata_init */
static int64_t realtime_offset;
static bool offset_known;

/* Nanoseconds since the TSC started: the same sum the C library does. */
static int64_t monotonic_now(void) {
    uint64_t tsc = tsc_now();
    return (int64_t)(tsc / tsc_per_ms * 1000000ull + tsc % tsc_per_ms * 1000000ull / tsc_per_ms);
}

void vdata_init(void) {
    if (tsc_per_ms == 0) {
        kprintf("vdata: no TSC rate: programs read the clocks by system call\n");
    } else {
        realtime_offset = (int64_t)rtc_now() * 1000000000ll - monotonic_now();
        offset_known = true;
    }
    frame = pmm_alloc_page_for(PAGE_SHARED);
    if (frame == 0) {
        kprintf("vdata: no memory: programs read the clocks by system call\n");
        return;
    }
    struct inos_vdata *v = phys_to_virt(frame);
    memset(v, 0, PAGE_SIZE);
    v->tsc_per_ms = tsc_per_ms;             /* 0: not known, make the system call */
    v->realtime_offset_ns = realtime_offset;
    v->abi_version = INOS_ABI_VERSION;
    v->magic = INOS_VDATA_MAGIC;
}

bool vdata_map(uint64_t space) {
    uint64_t page = frame;
    if (page == 0) {
        /* No time page: map a zeroed one, so the library finds no magic
           and makes the system call (rather than faulting). */
        page = pmm_alloc_page_for(PAGE_SHARED);
        if (page == 0) return false;
        memset(phys_to_virt(page), 0, PAGE_SIZE);
    } else {
        pmm_page_share(page);
    }
    if (!vmm_map_user(space, INOS_VDATA_ADDRESS, page, PTE_USER | PTE_NO_EXECUTE)) {
        pmm_page_put(page);
        return false;
    }
    return true;
}

bool vdata_realtime_offset(int64_t *offset) {
    *offset = realtime_offset;
    return offset_known;
}
