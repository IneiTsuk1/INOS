#include <stdbool.h>
#include <stddef.h>
#include "acpi.h"
#include "limine.h"
#include "memory.h"
#include "vmm.h"
#include "string.h"

/* Ask Limine where the RSDP is: the "root system description pointer"
   that the firmware left in memory, which leads to all the other tables. */
__attribute__((used, section(".limine_requests")))
static volatile struct limine_rsdp_request rsdp_request = {
    .id = LIMINE_RSDP_REQUEST_ID,
    .revision = 0,
};

struct __attribute__((packed)) rsdp {
    char signature[8];          /* "RSD PTR "                              */
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;           /* 0: ACPI 1.0, RSDT only. 2 or more: XSDT */
    uint32_t rsdt_address;      /* 32-bit pointers to the tables           */
    uint32_t length;            /* from here on: ACPI 2.0 and later        */
    uint64_t xsdt_address;      /* 64-bit pointers to the tables           */
};

/* ACPI tables are in memory the firmware keeps, which our page tables may
   not cover. Map every page of [phys, phys + length) at its HHDM address. */
static void *map_physical(uint64_t phys, uint64_t length) {
    uint64_t first = phys & ~(uint64_t)(PAGE_SIZE - 1);
    for (uint64_t page = first; page < phys + length; page += PAGE_SIZE) {
        vmm_map(page + hhdm_offset, page, PTE_WRITABLE | PTE_NO_EXECUTE);   /* as the rest of the HHDM */
    }
    return phys_to_virt(phys);
}

/* Map a table: first its header, to learn its length, then all of it. */
static const struct acpi_header *map_table(uint64_t phys) {
    const struct acpi_header *h = map_physical(phys, sizeof(struct acpi_header));
    return map_physical(phys, h->length);
}

static bool checksum_ok(const void *table, uint64_t length) {
    uint8_t sum = 0;
    for (uint64_t i = 0; i < length; i++) sum += ((const uint8_t *)table)[i];
    return sum == 0;
}

const struct acpi_header *acpi_find_table(const char *signature) {
    if (rsdp_request.response == NULL) return NULL;   /* no ACPI */
    /* With our base revision, Limine gives a virtual (HHDM) address. */
    uint64_t rsdp_phys = (uint64_t)rsdp_request.response->address - hhdm_offset;
    const struct rsdp *rsdp = map_physical(rsdp_phys, sizeof(struct rsdp));

    /* The XSDT (ACPI 2.0+) holds 8-byte table addresses, the RSDT 4-byte ones. */
    bool use_xsdt = rsdp->revision >= 2 && rsdp->xsdt_address != 0;
    const struct acpi_header *root = map_table(use_xsdt ? rsdp->xsdt_address : rsdp->rsdt_address);
    if (!checksum_ok(root, root->length)) return NULL;
    size_t entry_size = use_xsdt ? 8 : 4;
    size_t count = (root->length - sizeof(*root)) / entry_size;
    const uint8_t *entries = (const uint8_t *)(root + 1);

    for (size_t i = 0; i < count; i++) {
        uint64_t phys = 0;
        memcpy(&phys, entries + i * entry_size, entry_size);   /* may not be aligned */
        const struct acpi_header *table = map_table(phys);
        if (memcmp(table->signature, signature, 4) == 0 && checksum_ok(table, table->length)) {
            return table;
        }
    }
    return NULL;
}
