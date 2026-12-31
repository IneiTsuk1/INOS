#include <stdbool.h>
#include <stddef.h>
#include "acpi.h"
#include "limine.h"
#include "memory.h"
#include "vmm.h"
#include "print.h"
#include "string.h"
#include "panic.h"
#include "heap.h"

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
            panic("ACPI: out of memory for page tables");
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

/* Table number `index` of those that the root table lists, or NULL after the last. */
static const struct acpi_header *table_at(size_t index) {
    if (rsdp_request.response == NULL) return NULL;   /* no ACPI */
    /* With our base revision, Limine gives a virtual (HHDM) address. */
    uint64_t rsdp_phys = (uint64_t)rsdp_request.response->address - hhdm_offset;
    const struct rsdp *rsdp = map_physical(rsdp_phys, sizeof(struct rsdp));

    /* The XSDT (ACPI 2.0+) holds 8-byte table addresses, the RSDT 4-byte ones. */
    bool use_xsdt = rsdp->revision >= 2 && rsdp->xsdt_address != 0;
    const struct acpi_header *root = map_table(use_xsdt ? rsdp->xsdt_address : rsdp->rsdt_address);
    if (!checksum_ok(root, root->length)) return NULL;
    size_t entry_size = use_xsdt ? 8 : 4;
    if (index >= (root->length - sizeof(*root)) / entry_size) return NULL;
    uint64_t phys = 0;
    memcpy(&phys, (const uint8_t *)(root + 1) + index * entry_size, entry_size);   /* may not be aligned */
    return map_table(phys);
}

const struct acpi_header *acpi_find_table(const char *signature) {
    const struct acpi_header *table;
    for (size_t i = 0; (table = table_at(i)) != NULL; i++) {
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
#define FADT_SCI_INT     46         /* 16 bits: the ISA IRQ of the SCI */
#define FADT_SMI_CMD     48
#define FADT_ACPI_ENABLE 52
#define FADT_PM1A_EVT    56         /* PM1 event blocks: status, then enable */
#define FADT_PM1B_EVT    60
#define FADT_PM1A_CNT    64
#define FADT_PM1B_CNT    68
#define FADT_GPE0_BLK    80         /* general-purpose events: status, then enable */
#define FADT_GPE1_BLK    84
#define FADT_PM1_EVT_LEN 88         /* 8 bits: both registers of a PM1 event block */
#define FADT_GPE0_LEN    92
#define FADT_GPE1_LEN    93
#define FADT_FLAGS       112
#define FADT_RESET_REG   116        /* a 12-byte generic address structure */
#define FADT_RESET_VALUE 128
#define RESET_REG_SUP    (1u << 10)
#define FADT_X_DSDT      140        /* 64-bit, ACPI 2.0+ */
#define SLP_EN           (1u << 13)
#define SCI_EN           1u

#include "io.h"
#include "irq.h"
#include "pci.h"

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

/* The DSDT, which only the FADT points at, or NULL. */
static const struct acpi_header *find_dsdt(void) {
    const struct acpi_header *fadt = acpi_find_table("FACP");
    if (fadt == NULL || fadt->length < FADT_DSDT + 4) return NULL;
    uint64_t phys = 0;
    if (fadt->length >= FADT_X_DSDT + 8) memcpy(&phys, (const uint8_t *)fadt + FADT_X_DSDT, 8);
    if (phys == 0) phys = read32(fadt, FADT_DSDT);
    return phys ? map_table(phys) : NULL;
}

/* ---- The devices that the firmware names ----------------------------------- *

   What is on no bus that can be asked, such as a laptop's touchpad, has a name
   in the DSDT or an SSDT: three or four letters or digits for the maker, and
   four hexadecimal digits. In AML that is a string (0x0D, the text, 0), or a
   number (0x0C and 4 bytes) after _HID or _CID, with 5 bits for each letter.
   As with \_S5 we look for the bytes. So a name may also be of a device that
   this model does not have: only running the AML would tell. */

typedef bool (*id_fn)(const char *id, void *context);      /* true: stop */

static bool is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
}

static bool is_id(const char *s, size_t length) {
    if (length != 7 && length != 8) return false;
    for (size_t i = 0; i < length; i++) {
        bool letter = (s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= '0' && s[i] <= '9');
        if (i >= length - 4 ? !is_hex(s[i]) : !letter) return false;
    }
    return true;
}

static bool each_id_in(const struct acpi_header *table, id_fn each, void *context) {
    static const char digits[] = "0123456789ABCDEF";
    const uint8_t *bytes = (const uint8_t *)table;
    for (uint32_t i = sizeof(*table); i + 9 <= table->length; i++) {
        char id[ACPI_ID_SIZE] = { 0 };
        const uint8_t *p = bytes + i;
        if (p[0] == 0x0D) {
            size_t length = 0;
            while (length < 9 && i + 1 + length < table->length && p[1 + length]) length++;
            if (i + 1 + length >= table->length || !is_id((const char *)p + 1, length)) continue;
            memcpy(id, p + 1, length);
        } else if ((memcmp(p, "_HID", 4) == 0 || memcmp(p, "_CID", 4) == 0) && p[4] == 0x0C) {
            id[0] = (char)('@' + ((p[5] >> 2) & 0x1F));
            id[1] = (char)('@' + (((p[5] & 3) << 3) | (p[6] >> 5)));
            id[2] = (char)('@' + (p[6] & 0x1F));
            for (int n = 0; n < 4; n++) id[3 + n] = digits[(p[7 + n / 2] >> (n % 2 ? 0 : 4)) & 0x0F];
            if (!is_id(id, 7)) continue;
        } else {
            continue;
        }
        if (each(id, context)) return true;
    }
    return false;
}

static bool each_id(id_fn each, void *context) {
    const struct acpi_header *table = find_dsdt();
    if (table && checksum_ok(table, table->length) && each_id_in(table, each, context)) return true;
    for (size_t i = 0; (table = table_at(i)) != NULL; i++) {
        if (memcmp(table->signature, "SSDT", 4) != 0 || !checksum_ok(table, table->length)) continue;
        if (each_id_in(table, each, context)) return true;
    }
    return false;
}

static bool same_id(const char *id, void *context) {
    return strcmp(id, context) == 0;
}

bool acpi_names_device(const char *id) {
    return each_id(same_id, (void *)id);
}

#define IDS_MAX 128
struct id_list {
    char ids[IDS_MAX][ACPI_ID_SIZE];
    int count;
};

static bool list_id(const char *id, void *context) {
    struct id_list *list = context;
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->ids[i], id) == 0) return false;
    }
    memcpy(list->ids[list->count++], id, ACPI_ID_SIZE);
    return list->count == IDS_MAX;
}

void acpi_devices_list(void) {
    struct id_list *list = kmalloc(sizeof(*list));
    if (list == NULL) return;
    list->count = 0;
    each_id(list_id, list);
    for (int i = 0; i < list->count; i++) {
        kprintf("%s%s", list->ids[i], i % 8 == 7 || i == list->count - 1 ? "\n" : " ");
    }
    if (list->count == 0) kprintf("none\n");
    kfree(list);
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

/* Still in legacy mode? Ask the firmware to switch ACPI on. In legacy
   mode the firmware handles power events itself (through SMIs), and the
   SCI never comes. */
static void enable_acpi_mode(const struct acpi_header *fadt, uint16_t pm1a_cnt) {
    uint32_t smi_cmd = read32(fadt, FADT_SMI_CMD);
    uint8_t enable = ((const uint8_t *)fadt)[FADT_ACPI_ENABLE];
    if (!(inw(pm1a_cnt) & SCI_EN) && smi_cmd && enable) {
        outb((uint16_t)smi_cmd, enable);
        for (int i = 0; i < 1000000 && !(inw(pm1a_cnt) & SCI_EN); i++) __asm__ volatile ("pause");
    }
}

bool acpi_power_off(void) {
    const struct acpi_header *fadt = acpi_find_table("FACP");
    if (fadt == NULL) return false;
    const struct acpi_header *dsdt = find_dsdt();
    uint16_t pm1a = (uint16_t)read32(fadt, FADT_PM1A_CNT);
    uint16_t pm1b = (uint16_t)read32(fadt, FADT_PM1B_CNT);
    if (dsdt == NULL || pm1a == 0) return false;
    uint8_t typ_a, typ_b;
    if (!find_s5(dsdt, &typ_a, &typ_b)) return false;

    enable_acpi_mode(fadt, pm1a);
    __asm__ volatile ("cli");
    outw(pm1a, (uint16_t)((typ_a << 10) | SLP_EN));
    if (pm1b) outw(pm1b, (uint16_t)((typ_b << 10) | SLP_EN));
    for (int i = 0; i < 10000000; i++) __asm__ volatile ("pause");   /* it takes a moment */
    return false;                                                   /* still here: it did not work */
}

/* ---- The power button (item 50) -------------------------------------------- *

   Fixed ACPI events, such as the power button, set a bit in the PM1
   status register; if the same bit is set in the PM1 enable register,
   the chipset raises the SCI ("system control interrupt"), an ordinary
   ISA IRQ (9 on PCs), level triggered: it stays raised until the status
   bit is cleared, which is done by writing a 1 to it. Each PM1 event
   block holds the status register, then the enable register, each half
   of the block's length. A second block (PM1b) may exist; it works the
   same way. The general-purpose events (GPEs) also raise the SCI. They
   need AML to handle, so we switch them all off. */

#define PWRBTN       (1u << 8)      /* in PM1 status and enable */
#define PM1_STATUS_ALL 0xC731u      /* every status bit the spec defines */

static uint16_t pm1_evt[2];         /* PM1a and PM1b event blocks (0: none) */
static uint8_t pm1_half;            /* the size of each register in a block */
static void (*power_pressed)(void);
static uint64_t sci_count, button_count;

static void sci_irq(void) {
    sci_count++;
    bool pressed = false;
    for (int i = 0; i < 2; i++) {
        if (pm1_evt[i] == 0) continue;
        uint16_t status = inw(pm1_evt[i]);
        if (status & PWRBTN) pressed = true;
        /* Clear what is set, even bits we do not handle, so the level
           triggered SCI goes away. */
        if (status & PM1_STATUS_ALL) outw(pm1_evt[i], status & PM1_STATUS_ALL);
    }
    if (pressed) {
        button_count++;
        if (power_pressed) power_pressed();
    }
}

/* Switch off a GPE block: all enable bits 0, all status bits cleared. */
static void gpe_off(uint32_t block, uint8_t length) {
    if (block == 0 || block > 0xFFFF || length == 0) return;
    for (uint8_t i = 0; i < length / 2; i++) outb((uint16_t)(block + length / 2 + i), 0);
    for (uint8_t i = 0; i < length / 2; i++) outb((uint16_t)(block + i), 0xFF);
}

bool acpi_power_button_init(void (*pressed)(void)) {
    const struct acpi_header *fadt = acpi_find_table("FACP");
    if (fadt == NULL || fadt->length < FADT_FLAGS) return false;
    const uint8_t *bytes = (const uint8_t *)fadt;
    uint16_t sci;
    memcpy(&sci, bytes + FADT_SCI_INT, 2);
    uint32_t a = read32(fadt, FADT_PM1A_EVT), b = read32(fadt, FADT_PM1B_EVT);
    uint8_t length = bytes[FADT_PM1_EVT_LEN];
    uint16_t pm1a_cnt = (uint16_t)read32(fadt, FADT_PM1A_CNT);
    if (sci >= 16 || a == 0 || a > 0xFFFF || b > 0xFFFF || length < 4 || pm1a_cnt == 0) return false;

    enable_acpi_mode(fadt, pm1a_cnt);
    if (!(inw(pm1a_cnt) & SCI_EN)) return false;            /* still legacy: no SCI for us */
    pm1_evt[0] = (uint16_t)a;
    pm1_evt[1] = (uint16_t)b;
    pm1_half = length / 2;
    gpe_off(read32(fadt, FADT_GPE0_BLK), bytes[FADT_GPE0_LEN]);
    gpe_off(read32(fadt, FADT_GPE1_BLK), bytes[FADT_GPE1_LEN]);
    power_pressed = pressed;
    for (int i = 0; i < 2; i++) {
        if (pm1_evt[i] == 0) continue;
        outw((uint16_t)(pm1_evt[i] + pm1_half), PWRBTN);    /* only the power button */
        outw(pm1_evt[i], PM1_STATUS_ALL);                    /* forget old events */
    }
    irq_register((uint8_t)sci, sci_irq);
    kprintf("ACPI: power button on IRQ %u\n", sci);
    return true;
}

void acpi_events_list(void) {
    if (pm1_evt[0] == 0) {
        kprintf("ACPI events: off (no SCI)\n");
        return;
    }
    kprintf("ACPI events: %lu SCIs, power button pressed %lu times\n", sci_count, button_count);
}

/* ---- Reset (item 50) ---------------------------------------------------------- *

   The FADT can name a reset register, and the value to write to it. It
   is a "generic address": in I/O space, memory, or PCI configuration
   space (bus 0; device, function and offset packed in the address). On
   PCs it is usually I/O port 0xCF9, value 6. */

#define GAS_MEMORY 0
#define GAS_IO     1
#define GAS_PCI    2

bool acpi_reset(void) {
    const struct acpi_header *fadt = acpi_find_table("FACP");
    if (fadt == NULL || fadt->length < FADT_RESET_VALUE + 1) return false;
    if (!(read32(fadt, FADT_FLAGS) & RESET_REG_SUP)) return false;
    const uint8_t *gas = (const uint8_t *)fadt + FADT_RESET_REG;
    uint64_t address;
    memcpy(&address, gas + 4, 8);
    uint8_t value = ((const uint8_t *)fadt)[FADT_RESET_VALUE];
    if (address == 0) return false;
    kprintf("Resetting through the ACPI reset register.\n");
    switch (gas[0]) {
    case GAS_IO:
        if (address > 0xFFFF) return false;
        outb((uint16_t)address, value);
        break;
    case GAS_MEMORY:
        *(volatile uint8_t *)map_physical(address, 1) = value;
        break;
    case GAS_PCI: {
        uint8_t device = (uint8_t)(address >> 32), function = (uint8_t)(address >> 16);
        uint8_t offset = (uint8_t)address;
        uint32_t old = pci_read32(0, device, function, offset & 0xFC);
        uint32_t shift = (offset & 3) * 8;
        pci_write32(0, device, function, offset & 0xFC, (old & ~(0xFFu << shift)) | ((uint32_t)value << shift));
        break;
    }
    default:
        return false;
    }
    for (int i = 0; i < 10000000; i++) __asm__ volatile ("pause");   /* it takes a moment */
    return false;
}
