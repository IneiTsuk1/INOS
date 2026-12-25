#include <stddef.h>
#include "msix.h"
#include "pci.h"
#include "cpu.h"
#include "lapic.h"
#include "memory.h"
#include "vmm.h"
#include "timer.h"
#include "print.h"
#include "e1000e.h"

#define E1000E_VENDOR 0x8086
#define E1000E_DEVICE 0x10d3        /* the Intel 82574L */

/* Card registers, in BAR 0 (Intel 82574 datasheet, chapter 10). */
#define REG_CTRL  0x0000            /* bit 26: reset the card               */
#define REG_ICR   0x00C0            /* interrupt causes; write 1s to clear  */
#define REG_ICS   0x00C8            /* write: set causes, as if they happened */
#define REG_IMS   0x00D0            /* write: allow these causes            */
#define REG_IMC   0x00D8            /* write: mask these causes             */
#define REG_IVAR  0x00E4            /* which MSI-X entry each cause uses    */
#define REG_EITR  0x00E8            /* + 4n: entry n's throttle; 0 = none   */
#define THROTTLE  78                /* in units of 256 ns                   */
#define CTRL_RESET (1u << 26)

/* The four queue causes, in ICR, ICS and IMS: RxQ0, RxQ1, TxQ0, TxQ1. */
static const uint32_t queue_cause[MSIX_QUEUES] = { 1u << 20, 1u << 21, 1u << 22, 1u << 23 };
static const char *const queue_name[MSIX_QUEUES] = { "receive 0", "receive 1", "transmit 0", "transmit 1" };

/* The MSI-X capability (ID 0x11) in configuration space. */
#define PCI_CAP_MSIX        0x11
#define MSIX_CONTROL_ENABLE (1u << 31)  /* bit 15 of the control word at +2 */
#define MSIX_CONTROL_MASK   (1u << 30)  /* bit 14: mask every entry at once */

/* One entry of the MSI-X table: 16 bytes. */
struct msix_entry {
    uint32_t address_low;
    uint32_t address_high;
    uint32_t data;
    uint32_t vector_control;        /* bit 0: this entry is masked */
};

static struct pci_device card;
static volatile uint32_t *regs;
static volatile struct msix_entry *table;
static int target[MSIX_QUEUES];
static uint64_t counts[MSIX_QUEUES];
static volatile int last_cpu[MSIX_QUEUES];
static volatile bool handled[MSIX_QUEUES];
static volatile bool raised[MSIX_QUEUES];   /* we asked for it and it has not come yet */
static uint64_t arrived[MSIX_QUEUES];       /* all of them, asked for or not */

/* Map `size` bytes of device memory at physical `phys`, uncached. */
static void *map_device(uint64_t phys, uint64_t size) {
    for (uint64_t page = phys & ~0xFFFull; page < phys + size; page += PAGE_SIZE) {
        if (!vmm_map(page + hhdm_offset, page, PTE_WRITABLE | PTE_NO_CACHE | PTE_NO_EXECUTE)) {
            return NULL;
        }
    }
    return (void *)(phys + hhdm_offset);
}

/* Each entry of the table is a whole MSI: an address that picks the CPU
   and data that picks the vector, so every interrupt can go to its own
   CPU, with its own vector, and be masked on its own. */
static void program_entry(int queue, int cpu) {
    volatile struct msix_entry *e = &table[queue];
    e->vector_control = 1;                                  /* masked while we change it */
    e->address_low = 0xFEE00000u | (cpus[cpu].lapic_id << 12);
    e->address_high = 0;
    e->data = MSIX_VECTOR_FIRST + queue;
    e->vector_control = 0;                                  /* unmasked */
    target[queue] = cpu;
}

bool msix_init(void) {
    if (!pci_find_id(E1000E_VENDOR, E1000E_DEVICE, &card)) return false;
    uint8_t cap = pci_find_capability(&card, PCI_CAP_MSIX);
    uint64_t bar0 = pci_bar_address(&card, 0);
    if (cap == 0 || bar0 == 0) return false;

    /* Where the table is: a BAR number (BIR, bits 0-2) and an offset. */
    uint32_t control = pci_read32(card.bus, card.device, card.function, cap);
    uint32_t table_info = pci_read32(card.bus, card.device, card.function, cap + 4);
    uint64_t table_bar = pci_bar_address(&card, table_info & 7);
    uint32_t entries = ((control >> 16) & 0x7FF) + 1;       /* table size - 1, in bits 0-10 */
    if (table_bar == 0 || entries < MSIX_QUEUES) return false;

    uint32_t command = pci_read32(card.bus, card.device, card.function, 0x04);
    pci_write32(card.bus, card.device, card.function, 0x04,
                command | (1u << 1) | (1u << 2) | (1u << 10));  /* memory, bus master, no INTx */

    /* All 128 KiB of registers: the packet rings and the MAC address are
       far past the first page (step 46). */
    regs = map_device(bar0, 0x20000);
    table = map_device(table_bar + (table_info & ~7u), entries * sizeof(struct msix_entry));
    if (regs == NULL || table == NULL) return false;

    /* Reset the card: the firmware may have used it. */
    regs[REG_CTRL / 4] |= CTRL_RESET;
    uint64_t start = timer_ticks();
    while ((regs[REG_CTRL / 4] & CTRL_RESET) && timer_ticks() - start < 10) { }
    regs[REG_IMC / 4] = 0xFFFFFFFF;                         /* mask every cause */
    /* At most one interrupt every 20 us from each queue: frames that come
       closer together share one. (A throttled entry sends its interrupt
       again when the time is up; e1000e.c then finds nothing new.) */
    for (uint32_t i = 0; i < 5; i++) regs[REG_EITR / 4 + i] = THROTTLE;

    /* MSI-X on, but with the whole function masked until the table is filled. */
    pci_write32(card.bus, card.device, card.function, cap,
                control | MSIX_CONTROL_ENABLE | MSIX_CONTROL_MASK);
    for (int q = 0; q < MSIX_QUEUES; q++) program_entry(q, q % cpu_count);
    pci_write32(card.bus, card.device, card.function, cap,
                (control | MSIX_CONTROL_ENABLE) & ~MSIX_CONTROL_MASK);

    /* IVAR: queue n's cause uses table entry n. Four bits per cause: the
       entry number (bits 0-2) and "valid" (bit 3). */
    uint32_t ivar = 0;
    for (int q = 0; q < MSIX_QUEUES; q++) ivar |= (uint32_t)(q | 8) << (4 * q);
    regs[REG_IVAR / 4] = ivar;
    uint32_t all = 0;
    for (int q = 0; q < MSIX_QUEUES; q++) all |= queue_cause[q];
    regs[REG_ICR / 4] = all;                                /* nothing pending */
    regs[REG_IMS / 4] = all;                                /* allow the four */

    kprintf("e1000e: MSI-X with %u table entries in BAR %u; queues on CPUs", entries, table_info & 7);
    for (int q = 0; q < MSIX_QUEUES; q++) kprintf(" %d", target[q]);
    kprintf("\n");
    return true;
}

bool msix_present(void) {
    return table != NULL;
}

bool msix_route(int queue, int cpu) {
    if (table == NULL || queue < 0 || queue >= MSIX_QUEUES) return false;
    if (cpu < 0 || cpu >= cpu_count || !cpus[cpu].online) return false;
    program_entry(queue, cpu);
    return true;
}

volatile uint32_t *msix_card_registers(void) {
    return table != NULL ? regs : NULL;
}

void msix_interrupt(int queue) {
    regs[REG_ICR / 4] = queue_cause[queue];                 /* handled: clear the cause */
    arrived[queue]++;
    if (queue < E1000E_RX_QUEUES) e1000e_receive_interrupt(queue);  /* frames have arrived (step 46) */
    else if (queue == 2) e1000e_transmit_interrupt();       /* there is room to send again */
    /* The rest is for msix_raise, which only counts what it asked for. */
    if (!__atomic_exchange_n(&raised[queue], false, __ATOMIC_ACQ_REL)) return;
    counts[queue]++;
    last_cpu[queue] = cpu_current()->index;
    __atomic_store_n(&handled[queue], true, __ATOMIC_RELEASE);
}

int msix_raise(int queue) {
    if (table == NULL || queue < 0 || queue >= MSIX_QUEUES) return -1;
    handled[queue] = false;
    __atomic_store_n(&raised[queue], true, __ATOMIC_RELEASE);
    regs[REG_IMS / 4] = queue_cause[queue];                 /* the driver may have masked it */
    regs[REG_ICS / 4] = queue_cause[queue];                 /* "this queue has work" */
    uint64_t start = timer_ticks();
    while (!__atomic_load_n(&handled[queue], __ATOMIC_ACQUIRE)) {
        if (timer_ticks() - start > 10) return -1;
        __asm__ volatile ("pause");
    }
    return last_cpu[queue];
}

int msix_target(int queue) {
    return target[queue];
}

uint64_t msix_count(int queue) {
    return counts[queue];
}

uint64_t msix_total(int queue) {
    return arrived[queue];
}

const char *msix_queue_name(int queue) {
    return queue_name[queue];
}
