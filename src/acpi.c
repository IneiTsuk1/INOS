#include <stdbool.h>
#include <stddef.h>
#include "acpi.h"
#include "limine.h"
#include "memory.h"
#include "vmm.h"
#include "print.h"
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
        if (vmm_translate(page + hhdm_offset)) continue;     /* already in the direct map */
        if (!vmm_map(page + hhdm_offset, page, PTE_WRITABLE | PTE_NO_EXECUTE)) {
            kprintf("ACPI: out of memory for page tables\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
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

/* ---- Power off (S5) ------------------------------------------------------- *

   The FADT ("FACP") says where the PM1 control registers are. Writing a
   "sleep type" with the SLP_EN bit set to them puts the machine to sleep;
   sleep state S5 is "soft off". The S5 sleep type is not in the FADT but
   in the DSDT, as AML bytecode for a package called \_S5:

       08 5F 53 35 5F 12 ...    Name (_S5, Package (...) { a, b, ... })

   A full AML interpreter is a big job; like most hobby kernels we just
   find those bytes and read the first two numbers of the package. */

#define FADT_DSDT        40         /* 32-bit physical address */
#define FADT_SMI_CMD     48
#define FADT_ACPI_ENABLE 52
#define FADT_PM1A_CNT    64
#define FADT_PM1B_CNT    68
#define FADT_X_DSDT      140        /* 64-bit, ACPI 2.0+ */
#define SLP_EN           (1u << 13)
#define SCI_EN           1u

#include "io.h"

static uint32_t read32(const void *table, size_t offset) {
    uint32_t value;
    memcpy(&value, (const uint8_t *)table + offset, 4);
    return value;
}

/* One AML integer: ZeroOp 0, OneOp 1, or BytePrefix 0x0A and a byte. */
static const uint8_t *aml_byte(const uint8_t *p, uint8_t *out) {
    if (*p == 0x0A) { *out = p[1]; return p + 2; }
    if (*p == 0x00 || *p == 0x01) { *out = *p; return p + 1; }
    if (*p == 0xFF) { *out = 0xFF; return p + 1; }     /* OnesOp */
    return NULL;
}

/* Find \_S5 in the DSDT: its first two values are SLP_TYPa and SLP_TYPb. */
static bool find_s5(const struct acpi_header *dsdt, uint8_t *a, uint8_t *b) {
    const uint8_t *bytes = (const uint8_t *)dsdt;
    for (uint32_t i = sizeof(*dsdt); i + 8 < dsdt->length; i++) {
        if (memcmp(bytes + i, "_S5_", 4) != 0) continue;
        /* NameOp (0x08) before it, maybe with a root '\' in between. */
        bool named = bytes[i - 1] == 0x08 || (bytes[i - 1] == '\\' && bytes[i - 2] == 0x08);
        const uint8_t *p = bytes + i + 4;
        if (!named || *p != 0x12) continue;              /* PackageOp */
        p++;
        p += ((*p & 0xC0) >> 6) + 1;                     /* PkgLength: 1 to 4 bytes */
        p++;                                             /* NumElements */
        if ((p = aml_byte(p, a)) == NULL) continue;
        if (aml_byte(p, b) == NULL) *b = 0;
        return true;
    }
    return false;
}

bool acpi_power_off(void) {
    const struct acpi_header *fadt = acpi_find_table("FACP");
    if (fadt == NULL) return false;
    uint64_t dsdt_phys = 0;
    if (fadt->length >= FADT_X_DSDT + 8) memcpy(&dsdt_phys, (const uint8_t *)fadt + FADT_X_DSDT, 8);
    if (dsdt_phys == 0) dsdt_phys = read32(fadt, FADT_DSDT);
    uint16_t pm1a = (uint16_t)read32(fadt, FADT_PM1A_CNT);
    uint16_t pm1b = (uint16_t)read32(fadt, FADT_PM1B_CNT);
    if (dsdt_phys == 0 || pm1a == 0) return false;
    uint8_t typ_a, typ_b;
    if (!find_s5(map_table(dsdt_phys), &typ_a, &typ_b)) return false;

    /* Still in legacy mode? Ask the firmware to switch ACPI on first. */
    uint32_t smi_cmd = read32(fadt, FADT_SMI_CMD);
    uint8_t enable = ((const uint8_t *)fadt)[FADT_ACPI_ENABLE];
    if (!(inw(pm1a) & SCI_EN) && smi_cmd && enable) {
        outb((uint16_t)smi_cmd, enable);
        for (int i = 0; i < 1000000 && !(inw(pm1a) & SCI_EN); i++) __asm__ volatile ("pause");
    }
    __asm__ volatile ("cli");
    outw(pm1a, (uint16_t)((typ_a << 10) | SLP_EN));
    if (pm1b) outw(pm1b, (uint16_t)((typ_b << 10) | SLP_EN));
    for (int i = 0; i < 10000000; i++) __asm__ volatile ("pause");   /* it takes a moment */
    return false;                                                   /* still here: it did not work */
}
