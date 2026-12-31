#include <stddef.h>
#include "iommu.h"
#include "acpi.h"
#include "devguard.h"
#include "lock.h"
#include "memory.h"
#include "msi.h"
#include "pci.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "tsc.h"

/* Intel's IOMMU, VT-d ("Virtualization Technology for Directed I/O"; the
   numbers in brackets are chapters of its specification).

   A machine has one or more units, each in front of some of its devices. The
   ACPI table DMAR says where they are. For each access a unit looks up who
   asks, the "source id" (bus, device and function in 16 bits), in two tables:
   the root table has a context table per bus, and that has an entry per device
   and function. The entry points at page tables like the CPU's, 9 bits of the
   address per level. We give every device its own.

   Units remember what they looked up. To make them forget, one puts orders in
   a queue in memory, the last of which writes a number to memory when all
   before it are done. */

/* Registers [11.4]. */
#define REG_VERSION   0x00
#define REG_CAP       0x08          /* 64 bits */
#define REG_ECAP      0x10          /* 64 bits */
#define REG_COMMAND   0x18
#define REG_STATUS    0x1C
#define REG_ROOT      0x20          /* 64 bits: the root table */
#define REG_FAULTS    0x34          /* fault status */
#define REG_FAULT_CONTROL 0x38      /* and after it an MSI's data and address */
#define REG_PROTECTED 0x64          /* memory that firmware closed to all DMA */
#define REG_QUEUE_TAIL 0x88         /* 64 bits */
#define REG_QUEUE     0x90          /* 64 bits */

/* In the command and the status register. Some commands happen once: they may
   not be written again with the next one. */
#define TRANSLATE     (1u << 31)
#define SET_ROOT      (1u << 30)
#define FLUSH_WRITES  (1u << 27)
#define QUEUE_ON      (1u << 26)
#define STAYS         0x96FFFFFFu

#define CAP_DOMAIN_BITS(c) (4 + 2 * (int)((c) & 7))
#define CAP_WRITE_BUFFER (1ull << 4)    /* it must be told when an entry is new */
#define CAP_CACHES_NONE  (1ull << 7)    /* it remembers even that there was no entry */
#define CAP_3_LEVELS     (1ull << 9)    /* 39 bits of address */
#define CAP_4_LEVELS     (1ull << 10)   /* 48 bits */
#define CAP_FAULTS_AT(c) ((uint32_t)((c) >> 24 & 0x3FF) * 16)
#define CAP_FAULTS(c)    ((int)((c) >> 40 & 0xFF) + 1)
#define CAP_DRAIN(c)     ((c) >> 54 & 3)
#define ECAP_COHERENT    (1ull << 0)    /* it looks in the CPU's caches for its tables */
#define ECAP_QUEUE       (1ull << 1)

#define FAULTS_LOST      1u             /* write 1 to clear */
#define FAULT_MASKED     (1u << 31)
#define PROTECTED_ON     (1u << 31)
#define PROTECTED_STATUS 1u

/* A context entry's low half; its high half has the levels and the domain, a
   number of ours for each set of page tables. */
#define ENTRY_PRESENT    1ull
#define ENTRY_SILENT     2ull           /* faults are not reported; works without PRESENT */
#define PAGE_READ        1ull
#define PAGE_WRITE       2ull
#define ADDRESS_MASK     0x000FFFFFFFFFF000ull
/* Bits 52 to 61 of a page's entry are ours: how often it was allowed. */
#define USES_SHIFT       52
#define ONE_USE          (1ull << USES_SHIFT)
#define USES(e)          ((e) >> USES_SHIFT & 0x3FF)
#define MOST_USES        0x3FF

/* Orders in the queue [6.5.2]. */
#define ORDER_CONTEXTS   (1ull | 1ull << 4)     /* forget all context entries */
#define ORDER_CONTEXT    (1ull | 3ull << 4)     /* one device's */
#define ORDER_PAGES      (2ull | 1ull << 4)     /* forget all page entries */
#define ORDER_DOMAIN     (2ull | 2ull << 4)     /* one domain's */
#define ORDER_TELL       (5ull | 1ull << 5)     /* write the high half's 32 bits */
#define QUEUE_LENGTH     256                    /* a page of 16 bytes each */

/* The DMAR table [8]. */
#define DMAR_FIRST       48             /* where its parts begin */
#define DMAR_UNIT        0
#define DMAR_RESERVED    1              /* memory that firmware uses with a device */
#define UNIT_SCOPES      16
#define RESERVED_SCOPES  24
#define SCOPE_DEVICE     1
#define SCOPE_BRIDGE     2              /* with everything behind it */

#define MAX_UNITS        8
#define MAX_SPACES       64
#define MAX_IDS          3              /* source ids of one device */
#define MAX_BRIDGES      16             /* one behind the other */
#define RESERVE          32
#define TIMEOUT_MS       100

struct unit {
    volatile uint8_t *regs;
    uint64_t cap, ecap;
    int levels;
    const uint8_t *part;                /* its part of the DMAR table */
    uint64_t *root;
    struct { uint64_t low, high; } *queue;
    volatile uint32_t *told;            /* where ORDER_TELL writes */
    uint64_t told_phys;
    uint32_t tail, number;
    struct lock lock;                   /* the queue, and the context tables */
    uint64_t faults;
    bool broken;                        /* it did not do what it was told */
};

struct dma_space {
    struct unit *unit;
    uint16_t ids[MAX_IDS];              /* who gets here */
    int id_count;
    uint16_t domain;
    uint64_t *top;
    struct lock lock;                   /* the page tables */
    uint64_t pages, tables;             /* that it reaches; that its tables take */
    bool cut;
};

static struct unit units[MAX_UNITS];
static int unit_count;
static const uint8_t *dmar;
static uint32_t dmar_length;
static struct dma_space spaces[MAX_SPACES];
static int space_count;
static struct lock spaces_lock;         /* for making one */

/* Pages for tables, for when there is no memory: a disk that could not reach
   a page then would fail a write. */
static uint64_t reserve[RESERVE];
static int reserved;
static struct lock reserve_lock;

static uint32_t read32(const struct unit *u, uint32_t reg) { return *(volatile uint32_t *)(u->regs + reg); }
static uint64_t read64(const struct unit *u, uint32_t reg) { return *(volatile uint64_t *)(u->regs + reg); }
static void write32(struct unit *u, uint32_t reg, uint32_t v) { *(volatile uint32_t *)(u->regs + reg) = v; }
static void write64(struct unit *u, uint32_t reg, uint64_t v) { *(volatile uint64_t *)(u->regs + reg) = v; }

static uint16_t id_of(const struct pci_device *d) {
    return (uint16_t)(d->bus << 8 | d->device << 3 | d->function);
}

/* Write a table's entry. A unit that does not look in the CPU's caches only
   sees what has gone to memory. */
static void put(const struct unit *u, uint64_t *entry, uint64_t value) {
    __atomic_store_n(entry, value, __ATOMIC_RELEASE);
    if (!(u->ecap & ECAP_COHERENT)) __asm__ volatile ("clflush %0" : "+m"(*entry));
}

/* A zeroed page for a table, 0 if there is none. Interrupts may be off. */
static uint64_t take_table(const struct unit *u) {
    uint64_t page = pmm_alloc_page_for(PAGE_TABLE);
    lock_acquire(&reserve_lock);
    if (page == 0 && reserved > 0) {
        page = reserve[--reserved];
    } else if (page != 0 && reserved < RESERVE) {
        uint64_t more = pmm_alloc_page_for(PAGE_TABLE);
        if (more) reserve[reserved++] = more;
    }
    lock_release(&reserve_lock);
    if (page == 0) return 0;
    uint64_t *table = phys_to_virt(page);
    memset(table, 0, PAGE_SIZE);
    for (int i = 0; !(u->ecap & ECAP_COHERENT) && i < 512; i += 8) __asm__ volatile ("clflush %0" : "+m"(table[i]));
    return page;
}

/* ---- Orders ----------------------------------------------------------------- */

static bool wait_status(struct unit *u, uint32_t bit, uint32_t want) {
    uint64_t until = tsc_now() + tsc_per_ms * TIMEOUT_MS;
    while ((read32(u, REG_STATUS) & bit) != want) {
        if (tsc_now() > until) return false;
        __asm__ volatile ("pause");
    }
    return true;
}

static bool command(struct unit *u, uint32_t bit, bool on) {
    uint32_t now = read32(u, REG_STATUS) & STAYS;
    write32(u, REG_COMMAND, on ? now | bit : now & ~bit);
    /* The status bit goes on when a root table was taken, and off when writes were flushed. */
    return wait_status(u, bit, on && bit != FLUSH_WRITES ? bit : 0);
}

static void put_order(struct unit *u, uint64_t low, uint64_t high) {
    u->queue[u->tail].low = low;
    u->queue[u->tail].high = high;
    if (!(u->ecap & ECAP_COHERENT)) __asm__ volatile ("clflush %0" : "+m"(u->queue[u->tail]));
    u->tail = (u->tail + 1) % QUEUE_LENGTH;
}

/* Have the unit do the orders that were put, and wait until it has. u->lock held. */
static void carry_out(struct unit *u) {
    uint32_t number = ++u->number;
    put_order(u, ORDER_TELL | (uint64_t)number << 32, u->told_phys);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    write64(u, REG_QUEUE_TAIL, u->tail * 16);
    uint64_t until = tsc_now() + tsc_per_ms * TIMEOUT_MS;
    while (__atomic_load_n(u->told, __ATOMIC_ACQUIRE) != number) {
        if (u->broken || tsc_now() > until) {
            if (!u->broken) kprintf_error("VT-d: a unit does not do what it is told (status %x)\n", read32(u, REG_FAULTS));
            u->broken = true;
            return;
        }
        __asm__ volatile ("pause");
    }
}

/* Forget the domain's pages. */
static void forget_pages(struct unit *u, uint16_t domain) {
    lock_acquire(&u->lock);
    put_order(u, ORDER_DOMAIN | CAP_DRAIN(u->cap) << 6 | (uint64_t)domain << 16, 0);
    carry_out(u);
    lock_release(&u->lock);
}

/* ---- Who is who --------------------------------------------------------------- */

static uint32_t config(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset) {
    return pci_read32(bus, device, function, offset);
}

/* Is the device in this list of scopes? Each is a way through the bridges from
   a bus that has a fixed number. */
static bool in_scopes(const struct pci_device *d, const uint8_t *at, const uint8_t *end) {
    while (at + 6 <= end && at[1] >= 8 && at[1] % 2 == 0 && at + at[1] <= end) {
        uint8_t type = at[0], bus = at[5];
        const uint8_t *way = at + 6, *last = at + at[1] - 2;
        at += at[1];
        if (type != SCOPE_DEVICE && type != SCOPE_BRIDGE) continue;     /* the I/O APIC, the HPET */
        for (; way < last; way += 2) bus = (uint8_t)(config(bus, way[0], way[1], 0x18) >> 8);
        if (d->bus == bus && d->device == way[0] && d->function == way[1]) return true;
        if (type == SCOPE_BRIDGE) {
            uint32_t buses = config(bus, way[0], way[1], 0x18);
            if (d->bus >= (buses >> 8 & 0xFF) && d->bus <= (buses >> 16 & 0xFF)) return true;
        }
    }
    return false;
}

static uint16_t part_word(const uint8_t *p, int at) { return (uint16_t)(p[at] | p[at + 1] << 8); }

/* The next part of the DMAR table of this type. NULL: no more. */
static const uint8_t *next_part(const uint8_t *after, uint16_t type) {
    const uint8_t *end = dmar + dmar_length, *p = after ? after + part_word(after, 2) : dmar + DMAR_FIRST;
    for (; p + 4 <= end; p += part_word(p, 2)) {
        uint16_t length = part_word(p, 2);
        if (length < 4 || length > end - p) return NULL;
        if (part_word(p, 0) == type && length >= (type == DMAR_UNIT ? UNIT_SCOPES : RESERVED_SCOPES)) return p;
    }
    return NULL;
}

/* The unit in front of a device: the one that names it, else the one for all
   the rest. */
static struct unit *unit_of(const struct pci_device *d) {
    const uint8_t *rest = NULL, *found = NULL;
    for (const uint8_t *p = NULL; !found && (p = next_part(p, DMAR_UNIT)) != NULL;) {
        if (part_word(p, 6) != 0) continue;             /* another segment: we know only the first */
        if (p[4] & 1) rest = p;
        else if (in_scopes(d, p + UNIT_SCOPES, p + part_word(p, 2))) found = p;
    }
    if (!found) found = rest;
    for (int i = 0; i < unit_count; i++) if (units[i].part == found) return &units[i];
    return NULL;
}

/* The source ids that a device's accesses can come with. An old PCI bridge asks
   in its own name for those behind it [3.4.1]. */
static int find_ids(const struct pci_device *d, uint16_t ids[MAX_IDS]) {
    int n = 0;
    ids[n++] = id_of(d);
    struct pci_device bridge;
    uint8_t bus = d->bus;
    for (int i = 0; i < MAX_BRIDGES && bus != 0 && pci_bridge_to(bus, &bridge); i++, bus = bridge.bus) {
        uint8_t express = pci_find_capability(&bridge, 0x10);
        int kind = express ? (int)(config(bridge.bus, bridge.device, bridge.function, express) >> 20 & 0xF) : -1;
        if (express && kind != 7 && kind != 8) continue;        /* it passes the device's own id on */
        n = 1;                                                  /* the outermost bridge's count */
        if (kind == 7) ids[n++] = (uint16_t)(bus << 8);         /* PCI Express to PCI: its other side, */
        ids[n++] = id_of(&bridge);                              /* or itself */
    }
    return n;
}

/* ---- Context entries ------------------------------------------------------------ */

/* The entry of a source id, NULL if there is no memory for its table. u->lock held. */
static uint64_t *context_entry(struct unit *u, uint16_t id) {
    uint64_t *root = &u->root[(id >> 8) * 2];
    if (!(*root & ENTRY_PRESENT)) {
        uint64_t table = take_table(u);
        if (table == 0) return NULL;
        put(u, root, table | ENTRY_PRESENT);
    }
    return (uint64_t *)phys_to_virt(*root & ADDRESS_MASK) + (id & 0xFF) * 2;
}

/* Point a source id at a space's tables; `top` 0: at nothing, and silently. */
static bool set_context(struct unit *u, uint16_t id, uint64_t top, uint16_t domain) {
    lock_acquire(&u->lock);
    uint64_t *entry = context_entry(u, id);
    if (entry) {
        uint16_t old = (uint16_t)(entry[1] >> 8);
        if (top) put(u, &entry[1], (uint64_t)domain << 8 | (uint64_t)(u->levels - 2));
        put(u, &entry[0], top ? top | ENTRY_PRESENT : ENTRY_SILENT);
        /* What was not there is remembered as domain 0's, if at all. */
        put_order(u, ORDER_CONTEXT | (uint64_t)(top ? 0 : old) << 16 | (uint64_t)id << 32, 0);
        put_order(u, ORDER_DOMAIN | CAP_DRAIN(u->cap) << 6 | (uint64_t)(top ? domain : old) << 16, 0);
        carry_out(u);
    }
    lock_release(&u->lock);
    return entry != NULL;
}

/* Do not report what this source id does wrong any more. */
static void silence(struct unit *u, uint16_t id) {
    lock_acquire(&u->lock);
    uint64_t *entry = context_entry(u, id);
    if (entry) {
        put(u, &entry[0], entry[0] | ENTRY_SILENT);
        put_order(u, ORDER_CONTEXTS, 0);
        carry_out(u);
    }
    lock_release(&u->lock);
}

/* ---- Spaces ---------------------------------------------------------------------- */

/* The page's entry in the last table, NULL if there is none (`make`: or no
   memory for one). s->lock held. */
static uint64_t *page_entry(struct dma_space *s, uint64_t phys, bool make) {
    struct unit *u = s->unit;
    if (phys >> (12 + 9 * u->levels)) return NULL;
    uint64_t *table = s->top;
    for (int level = u->levels - 1; level > 0; level--) {
        uint64_t *entry = &table[phys >> (12 + 9 * level) & 511];
        if (*entry == 0) {
            uint64_t page = make ? take_table(u) : 0;
            if (page == 0) return NULL;
            s->tables++;
            put(u, entry, page | PAGE_READ | PAGE_WRITE);
        }
        table = phys_to_virt(*entry & ADDRESS_MASK);
    }
    return &table[phys >> 12 & 511];
}

static void forbid_pages(struct dma_space *s, uint64_t phys, uint64_t pages) {
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t *entry = page_entry(s, phys + i * PAGE_SIZE, false);
        if (entry == NULL || USES(*entry) == 0) {
            kprintf_error("VT-d: page %p was never allowed\n", (void *)(phys + i * PAGE_SIZE));
            continue;
        }
        uint64_t value = *entry - ONE_USE;
        if (USES(value) == 0) {
            value = 0;
            s->pages--;
        }
        put(s->unit, entry, value);
    }
}

static void vtd_forbid(struct dma_space *s, uint64_t phys, uint64_t pages) {
    lock_acquire(&s->lock);
    forbid_pages(s, phys, pages);
    lock_release(&s->lock);
}

static bool vtd_allow(struct dma_space *s, uint64_t phys, uint64_t pages, bool device_writes) {
    struct unit *u = s->unit;
    bool forget = u->cap & CAP_CACHES_NONE;
    uint64_t done = 0;
    lock_acquire(&s->lock);
    for (; done < pages && !s->cut; done++) {
        uint64_t page = phys + done * PAGE_SIZE;
        uint64_t *entry = page_entry(s, page, true);
        if (entry == NULL || USES(*entry) == MOST_USES) break;
        uint64_t old = *entry, uses = (old & ~ADDRESS_MASK & ~0xFFFull) + ONE_USE;
        uint64_t may = (old & PAGE_WRITE) | PAGE_READ | (device_writes ? PAGE_WRITE : 0);
        if (old == 0) s->pages++;
        else if (may & ~old) forget = true;             /* it may remember that it could only read */
        put(u, entry, page | uses | may);
    }
    if (done < pages) forbid_pages(s, phys, done);
    lock_release(&s->lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (u->cap & CAP_WRITE_BUFFER) {
        lock_acquire(&u->lock);
        command(u, FLUSH_WRITES, true);
        lock_release(&u->lock);
    }
    if (forget || done < pages) forget_pages(u, s->domain);
    return done == pages;
}

static void vtd_flush(struct dma_space *s) {
    forget_pages(s->unit, s->domain);
}

static void vtd_cut(struct dma_space *s) {
    __atomic_store_n(&s->cut, true, __ATOMIC_RELEASE);
    for (int i = 0; i < s->id_count; i++) set_context(s->unit, s->ids[i], 0, 0);
}

static struct dma_space *space_with(const struct unit *u, uint16_t id) {
    for (int i = 0; i < __atomic_load_n(&space_count, __ATOMIC_ACQUIRE); i++) {
        for (int k = 0; k < spaces[i].id_count && spaces[i].unit == u; k++) {
            if (spaces[i].ids[k] == id) return &spaces[i];
        }
    }
    return NULL;
}

static bool vtd_space(const struct pci_device *pci, struct dma_space **out) {
    struct unit *u = unit_of(pci);
    *out = NULL;
    if (u == NULL) return true;
    uint16_t ids[MAX_IDS];
    int count = find_ids(pci, ids);
    bool ok = true;
    lock_acquire(&spaces_lock);
    struct dma_space *s = NULL;
    for (int i = 0; i < count && s == NULL; i++) s = space_with(u, ids[i]);
    if (s == NULL) {
        uint64_t top = 0;
        bool room = space_count < MAX_SPACES && space_count + 1 < 1 << CAP_DOMAIN_BITS(u->cap);
        if (room) top = take_table(u);
        ok = top != 0;
        if (ok) {
            s = &spaces[space_count];
            *s = (struct dma_space){ .unit = u, .domain = (uint16_t)(space_count + 1), .top = phys_to_virt(top), .tables = 1 };
            __atomic_store_n(&space_count, space_count + 1, __ATOMIC_RELEASE);
        }
    }
    for (int i = 0; ok && i < count; i++) {
        bool known = false;
        for (int k = 0; k < s->id_count; k++) known |= s->ids[k] == ids[i];
        ok = !s->cut && (known || s->id_count < MAX_IDS) &&
             set_context(u, ids[i], (uint64_t)s->top - hhdm_offset, s->domain);
        if (!ok || known) continue;
        s->ids[s->id_count] = ids[i];
        __atomic_store_n(&s->id_count, s->id_count + 1, __ATOMIC_RELEASE);
    }
    lock_release(&spaces_lock);
    if (ok) *out = s;
    else kprintf_error("VT-d: no tables for %02x:%02x.%u\n", pci->bus, pci->device, pci->function);
    return ok;
}

/* ---- Faults ------------------------------------------------------------------------ */

/* A device wanted what it may not have, and did not get it. */
static void report(struct unit *u, uint16_t id, uint64_t address, bool write, uint8_t reason) {
    u->faults++;
    struct dma_space *s = space_with(u, id);
    struct device_guard *g = s ? guard_of_space(s) : NULL;
    if (g == NULL) {
        /* No driver uses it: the firmware may have left it running. Once is enough. */
        kprintf("[iommu] %02x:%02x.%u, which no driver uses, wanted to %s %p: not allowed\n", id >> 8, id >> 3 & 31,
                id & 7, write ? "write to" : "read", (void *)address);
        silence(u, id);
        return;
    }
    if (guard_strikes(g) < 4) {
        kprintf_error("[iommu] %02x:%02x.%u wanted to %s %p: not allowed (reason %u)\n", id >> 8, id >> 3 & 31, id & 7,
                      write ? "write to" : "read", (void *)address, reason);
    }
    guard_strike(g, write ? "wanted to write to memory that is not for it" : "wanted to read memory that is not for it");
}

static void fault_interrupt(void *context) {
    struct unit *u = context;
    uint32_t at = CAP_FAULTS_AT(u->cap);
    /* Its records are a ring; look at all of them, but not for ever. */
    for (int i = 0; i < CAP_FAULTS(u->cap); i++) {
        uint32_t record = at + (uint32_t)i * 16;
        if (!(read32(u, record + 12) & (1u << 31))) continue;
        uint64_t address = read64(u, record), who = read64(u, record + 8);
        write32(u, record + 12, 1u << 31);              /* it is free again */
        report(u, (uint16_t)who, address & ~0xFFFull, !(who >> 62 & 1), (uint8_t)(who >> 32));
    }
    write32(u, REG_FAULTS, FAULTS_LOST);
}

/* ---- At boot -------------------------------------------------------------------------- */

/* Does the unit only have the screen behind it? The firmware's picture is drawn
   from memory, and no driver of ours could say which: leave that one alone. */
static bool only_displays(const uint8_t *part) {
    if (part[4] & 1) return false;
    bool any = false;
    struct pci_device d;
    for (int i = 0; pci_nth(i, &d); i++) {
        if (!in_scopes(&d, part + UNIT_SCOPES, part + part_word(part, 2))) continue;
        if (d.class_code != 0x03) return false;
        any = true;
    }
    return any;
}

static bool map_registers(struct unit *u, uint64_t phys) {
    u->regs = pci_map_mmio(phys, PAGE_SIZE);
    if (u->regs == NULL) return false;
    u->cap = read64(u, REG_CAP);
    u->ecap = read64(u, REG_ECAP);
    uint64_t end = CAP_FAULTS_AT(u->cap) + (uint64_t)CAP_FAULTS(u->cap) * 16;
    return pci_map_mmio(phys, end) != NULL;
}

static bool unit_init(struct unit *u, const uint8_t *part) {
    uint64_t phys;
    memcpy(&phys, part + 8, 8);
    u->part = part;
    if (!map_registers(u, phys)) return false;
    u->levels = u->cap & CAP_4_LEVELS ? 4 : u->cap & CAP_3_LEVELS ? 3 : 0;
    if (u->levels == 0 || !(u->ecap & ECAP_QUEUE)) {
        kprintf("VT-d: the unit at %p is of a kind inos does not know: not used\n", (void *)phys);
        return false;
    }
    uint64_t root = take_table(u), queue = take_table(u), told = take_table(u);
    if (!root || !queue || !told) return false;         /* (at boot: then nothing works) */
    u->root = phys_to_virt(root);
    u->queue = phys_to_virt(queue);
    u->told = phys_to_virt(told);
    u->told_phys = told;

    /* The firmware or the boot loader may have used it. */
    if (!command(u, TRANSLATE, false) || !command(u, QUEUE_ON, false)) return false;
    write64(u, REG_ROOT, root);
    if (!command(u, SET_ROOT, true)) return false;
    write64(u, REG_QUEUE_TAIL, 0);
    write64(u, REG_QUEUE, queue);                       /* one page of orders */
    if (!command(u, QUEUE_ON, true)) return false;
    lock_acquire(&u->lock);
    put_order(u, ORDER_CONTEXTS, 0);
    put_order(u, ORDER_PAGES | CAP_DRAIN(u->cap) << 6, 0);
    carry_out(u);
    lock_release(&u->lock);
    if (u->broken) return false;

    /* Old faults are no news. Then an interrupt for each new one. */
    for (int i = 0; i < CAP_FAULTS(u->cap); i++) write32(u, CAP_FAULTS_AT(u->cap) + (uint32_t)i * 16 + 12, 1u << 31);
    write32(u, REG_FAULTS, read32(u, REG_FAULTS));
    uint32_t address, data;
    if (msi_take(fault_interrupt, u, &address, &data)) {
        write32(u, REG_FAULT_CONTROL + 4, data);
        write32(u, REG_FAULT_CONTROL + 8, address);
        write32(u, REG_FAULT_CONTROL + 12, 0);
        write32(u, REG_FAULT_CONTROL, 0);
    } else {
        write32(u, REG_FAULT_CONTROL, FAULT_MASKED);
        kprintf("VT-d: no interrupt left: nobody will hear of what is not allowed\n");
    }
    return true;
}

/* Memory that the firmware goes on using together with a device, such as a USB
   keyboard that it makes look like an old one. */
static void allow_reserved(void) {
    for (const uint8_t *p = NULL; (p = next_part(p, DMAR_RESERVED)) != NULL;) {
        uint64_t first, last;
        memcpy(&first, p + 8, 8);
        memcpy(&last, p + 16, 8);
        if (part_word(p, 6) != 0 || (first & 0xFFF) || last <= first) continue;
        struct pci_device d;
        for (int i = 0; pci_nth(i, &d); i++) {
            struct dma_space *s;
            if (!in_scopes(&d, p + RESERVED_SCOPES, p + part_word(p, 2)) || !vtd_space(&d, &s) || s == NULL) continue;
            bool ok = vtd_allow(s, first, (last - first + PAGE_SIZE) / PAGE_SIZE, true);
            kprintf("VT-d: %02x:%02x.%u shares %p-%p with the firmware%s\n", d.bus, d.device, d.function, (void *)first,
                    (void *)last, ok ? "" : ": no memory for that");
        }
    }
}

static bool switch_on(struct unit *u) {
    if (!command(u, TRANSLATE, true)) return false;
    if (u->cap & (3ull << 5) && read32(u, REG_PROTECTED) & PROTECTED_ON) {
        write32(u, REG_PROTECTED, 0);
        for (int i = 0; i < 100000 && (read32(u, REG_PROTECTED) & PROTECTED_STATUS); i++) __asm__ volatile ("pause");
    }
    return true;
}

static void vtd_list(void) {
    for (int i = 0; i < unit_count; i++) {
        const struct unit *u = &units[i];
        uint32_t version = read32(u, REG_VERSION);
        kprintf("Unit %d: Intel VT-d %u.%u, tables of %d levels, %lu accesses not allowed%s\n", i, version >> 4 & 15,
                version & 15, u->levels, u->faults, u->broken ? ", BROKEN" : "");
    }
    for (int i = 0; i < __atomic_load_n(&space_count, __ATOMIC_ACQUIRE); i++) {
        const struct dma_space *s = &spaces[i];
        const struct device_guard *g = guard_of_space(s);
        kprintf("  ");
        for (int k = 0; k < s->id_count; k++) {
            kprintf("%s%02x:%02x.%u", k ? ", " : "", s->ids[k] >> 8, s->ids[k] >> 3 & 31, s->ids[k] & 7);
        }
        kprintf(" (%s): ", g ? guard_driver(g) : "no driver");
        if (s->cut) kprintf("cut off: reaches nothing\n");
        else kprintf("reaches %lu pages, %lu pages of tables\n", s->pages, s->tables);
    }
}

static const struct iommu_ops vtd_ops = {
    .name = "Intel VT-d",
    .space = vtd_space,
    .allow = vtd_allow,
    .forbid = vtd_forbid,
    .flush = vtd_flush,
    .cut = vtd_cut,
    .list = vtd_list,
};

const struct iommu_ops *vtd_init(void) {
    const struct acpi_header *table = acpi_find_table("DMAR");
    if (table == NULL || table->length < DMAR_FIRST) return NULL;
    dmar = (const uint8_t *)table;
    dmar_length = table->length;
    for (const uint8_t *p = NULL; unit_count < MAX_UNITS && (p = next_part(p, DMAR_UNIT)) != NULL;) {
        if (part_word(p, 6) != 0 || only_displays(p)) continue;
        if (unit_init(&units[unit_count], p)) unit_count++;
        else memset(&units[unit_count], 0, sizeof(units[0]));
    }
    if (unit_count == 0) return NULL;
    allow_reserved();
    int on = 0;
    for (int i = 0; i < unit_count; i++) {
        if (switch_on(&units[i])) on++;
        else kprintf_error("VT-d: unit %d did not switch on: what is behind it is not guarded\n", i);
    }
    return on ? &vtd_ops : NULL;
}
