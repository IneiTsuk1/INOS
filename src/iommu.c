#include <stddef.h>
#include "iommu.h"
#include "cmdline.h"
#include "dma.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "string.h"

static const struct iommu_ops *ops;     /* NULL: none, or it is off */
static const char *why_off = "this machine has none that inos knows (QEMU: -device intel-iommu)";

void iommu_init(void) {
    if (cmdline_has("iommu=off")) {
        why_off = "switched off by iommu=off on the command line";
        return;
    }
    ops = vtd_init();
    if (ops) kprintf("IOMMU: %s: devices reach only the memory they are given\n", ops->name);
}

bool iommu_on(void) {
    return ops != NULL;
}

bool iommu_space(const struct pci_device *pci, struct dma_space **out) {
    *out = NULL;
    return ops == NULL || ops->space(pci, out);
}

void iommu_cut(struct dma_space *s) {
    if (s) ops->cut(s);
}

void iommu_list(void) {
    if (ops) ops->list();
    else kprintf("No IOMMU: %s. Devices can reach all memory.\n", why_off);
}

/* ---- For drivers (dma.h) ---------------------------------------------------- */

static uint64_t pages_of(uint64_t phys, uint64_t bytes) {
    return (align_up(phys + bytes) - align_down(phys)) / PAGE_SIZE;
}

static uint64_t take_pages(uint64_t pages, uint64_t alignment) {
    if (pages == 1 && alignment <= PAGE_SIZE) return pmm_alloc_page_for(PAGE_DMA);
    uint64_t at = pmm_alloc_contiguous(pages, alignment);
    if (at) pmm_set_owner(at, pages, PAGE_DMA);
    return at;
}

static void give_pages(uint64_t phys, uint64_t pages) {
    if (pages == 1) pmm_free_page(phys);
    else pmm_free_contiguous(phys, pages);
}

void *dma_alloc(struct device_guard *g, uint64_t pages, uint64_t alignment, uint64_t *phys) {
    uint64_t at = take_pages(pages, alignment);
    if (at == 0) return NULL;
    memset(phys_to_virt(at), 0, pages * PAGE_SIZE);
    if (!guard_note(g, at, pages)) {
        give_pages(at, pages);
        return NULL;
    }
    if (!dma_allow(g, at, pages * PAGE_SIZE, true)) {
        guard_forget(g, at, pages);
        give_pages(at, pages);
        return NULL;
    }
    *phys = at;
    return phys_to_virt(at);
}

void dma_free(struct device_guard *g, uint64_t phys, uint64_t pages) {
    if (!guard_forget(g, phys, pages)) {
        kprintf_error("dma: %s frees %lu pages at %p that it does not have\n", guard_driver(g), pages, (void *)phys);
        return;
    }
    dma_forbid(g, phys, pages * PAGE_SIZE);
    dma_flush(g);
    give_pages(phys, pages);
}

uint64_t dma_release(struct device_guard *g, bool quiet) {
    uint64_t phys, pages, kept = 0;
    while (guard_any_noted(g, &phys, &pages)) {
        if (quiet) {
            dma_free(g, phys, pages);
            continue;
        }
        guard_forget(g, phys, pages);
        dma_forbid(g, phys, pages * PAGE_SIZE);
        dma_flush(g);
        kept += pages;
    }
    return kept;
}

bool dma_allow(struct device_guard *g, uint64_t phys, uint64_t bytes, bool device_writes) {
    if (guard_is_cut(g) || !guard_dma(g)) return false;
    struct dma_space *s = guard_space(g);
    return s == NULL || ops->allow(s, align_down(phys), pages_of(phys, bytes), device_writes);
}

void dma_forbid(struct device_guard *g, uint64_t phys, uint64_t bytes) {
    struct dma_space *s = guard_space(g);
    if (s) ops->forbid(s, align_down(phys), pages_of(phys, bytes));
}

void dma_flush(struct device_guard *g) {
    struct dma_space *s = guard_space(g);
    if (s) ops->flush(s);
}
