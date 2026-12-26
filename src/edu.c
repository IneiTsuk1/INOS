#include <stddef.h>
#include "edu.h"
#include "devguard.h"
#include "pci.h"
#include "cpu.h"
#include "lapic.h"
#include "lock.h"
#include "memory.h"
#include "mutex.h"
#include "thread.h"
#include "timer.h"
#include "print.h"

#define EDU_VENDOR 0x1234
#define EDU_DEVICE 0x11e8

/* Its registers, in the memory of BAR 0 (QEMU's docs/specs/edu.rst). */
#define EDU_ID             0x00     /* 0xRRrr00ed: version RR.rr          */
#define EDU_IRQ_STATUS     0x24     /* the values that raised the interrupt */
#define EDU_IRQ_RAISE      0x60     /* write: raise an interrupt          */
#define EDU_IRQ_ACK        0x64     /* write: those bits are handled      */
#define EDU_DMA_FROM       0x80     /* 64 bits each */
#define EDU_DMA_TO         0x88
#define EDU_DMA_COUNT      0x90
#define EDU_DMA_COMMAND    0x98     /* bit 0: go (until it is done), bit 1: to memory */
#define EDU_DMA_BUFFER     0x40000  /* its own memory, 4 KiB, as the DMA engine sees it */
#define EDU_DMA_END        (1ull << 28)     /* it knows addresses of 28 bits */

/* The MSI capability (capability ID 5) in configuration space. */
#define PCI_CAP_MSI        0x05
#define MSI_CONTROL_ENABLE (1u << 16)   /* bit 0 of the control word at +2 */
#define MSI_CONTROL_64BIT  (1u << 23)   /* bit 7: the address has a high half */

/* The PCI command register (offset 0x04, the low 16 bits). */
#define PCI_COMMAND_MEMORY     (1u << 1)    /* answer to memory accesses (its BAR) */
#define PCI_COMMAND_BUS_MASTER (1u << 2)    /* may write to memory: an MSI is a write */
#define PCI_COMMAND_NO_INTX    (1u << 10)   /* do not use the old interrupt pin */

static struct pci_device card;
static struct device_guard *guard;
static volatile uint32_t *regs;
static uint8_t msi;                 /* offset of the MSI capability */
static bool is_64bit;
static int target = -1;             /* the CPU the MSI goes to */
static uint64_t counts[MAX_CPUS];   /* MSIs handled on each CPU */
static volatile int last_cpu;
static volatile bool handled;
static struct lock edu_lock;        /* one raise or reroute at a time */

static uint32_t config_read(uint8_t offset) {
    return pci_read32(card.bus, card.device, card.function, offset);
}

static void config_write(uint8_t offset, uint32_t value) {
    pci_write32(card.bus, card.device, card.function, offset, value);
}

/* Point the MSI at CPU `cpu`. An MSI is just a 32-bit memory write that
   the device makes: to address 0xFEE00000 + (APIC ID << 12), with the
   vector in the data. The local APICs see writes to that range as
   interrupts, so the address picks the CPU and the data picks the vector. */
static void program_msi(int cpu) {
    uint32_t control = config_read(msi);
    config_write(msi, control & ~MSI_CONTROL_ENABLE);       /* off while we change it */
    uint32_t address = 0xFEE00000u | (cpus[cpu].lapic_id << 12);
    uint32_t data = MSI_VECTOR;           /* fixed delivery, edge triggered */
    config_write(msi + 4, address);
    if (is_64bit) {
        config_write(msi + 8, 0);         /* the high half of the address */
        config_write(msi + 12, data);
    } else {
        config_write(msi + 8, data);
    }
    /* Enable, with one message (bits 4-6 of the control word, "multiple
       message enable", stay 0). */
    config_write(msi, (control & ~(7u << 20)) | MSI_CONTROL_ENABLE);
    target = cpu;
}

bool edu_init(void) {
    if (!pci_find_id(EDU_VENDOR, EDU_DEVICE, &card)) return false;
    uint64_t bar = pci_bar_address(&card, 0);
    msi = pci_find_capability(&card, PCI_CAP_MSI);
    if (bar == 0 || msi == 0) return false;

    /* Map the first page of its registers, uncached: they are a device. */
    regs = pci_map_bar(&card, 0, 0, PAGE_SIZE);
    if (regs == NULL) return false;

    guard = guard_add(&card, "edu");
    if (guard == NULL) {
        regs = NULL;
        return false;
    }
    uint32_t command = config_read(0x04);
    config_write(0x04, command | PCI_COMMAND_MEMORY | PCI_COMMAND_BUS_MASTER |
                       PCI_COMMAND_NO_INTX);
    is_64bit = config_read(msi) & MSI_CONTROL_64BIT;
    program_msi(0);

    uint32_t id = regs[EDU_ID / 4];
    kprintf("edu: version %u.%u at %p, MSI capability at 0x%x (%s addresses)\n",
            id >> 24, (id >> 16) & 0xFF, (void *)bar, msi, is_64bit ? "64-bit" : "32-bit");
    return true;
}

bool edu_present(void) {
    return regs != NULL;
}

bool edu_route(int cpu) {
    if (regs == NULL || cpu < 0 || cpu >= cpu_count || !cpus[cpu].online) return false;
    lock_acquire(&edu_lock);
    program_msi(cpu);
    lock_release(&edu_lock);
    return true;
}

void edu_interrupt(void) {
    uint32_t status = regs[EDU_IRQ_STATUS / 4];
    regs[EDU_IRQ_ACK / 4] = status;       /* even with MSI, the card wants an ack */
    int me = cpu_current()->index;
    counts[me]++;
    last_cpu = me;
    __atomic_store_n(&handled, true, __ATOMIC_RELEASE);
}

int edu_raise(void) {
    if (regs == NULL) return -1;
    handled = false;
    regs[EDU_IRQ_RAISE / 4] = 1;        /* interrupts are on: it may come to this CPU */
    uint64_t start = timer_ticks();
    while (!__atomic_load_n(&handled, __ATOMIC_ACQUIRE)) {
        if (timer_ticks() - start > 10) return -1;          /* 100 ms */
        __asm__ volatile ("pause");
    }
    return last_cpu;
}

static void write_wide(uint32_t reg, uint64_t value) {
    *(volatile uint64_t *)((volatile uint8_t *)regs + reg) = value;
}

bool edu_dma(uint64_t phys, uint32_t bytes, bool to_memory) {
    if (regs == NULL || bytes == 0 || bytes > PAGE_SIZE || phys + bytes > EDU_DMA_END) return false;
    static struct mutex busy;
    mutex_lock(&busy);
    write_wide(EDU_DMA_FROM, to_memory ? EDU_DMA_BUFFER : phys);
    write_wide(EDU_DMA_TO, to_memory ? phys : EDU_DMA_BUFFER);
    write_wide(EDU_DMA_COUNT, bytes);
    write_wide(EDU_DMA_COMMAND, 1 | (to_memory ? 2 : 0));
    bool done = false;
    for (int i = 0; i < 100 && !done; i++) {                /* it takes 100 ms */
        thread_sleep(10);
        done = !(regs[EDU_DMA_COMMAND / 4] & 1);
    }
    mutex_unlock(&busy);
    return done;
}

struct device_guard *edu_guard(void) {
    return guard;
}

int edu_target(void) {
    return target;
}

uint64_t edu_count(int cpu) {
    return counts[cpu];
}

uint64_t edu_total(void) {
    uint64_t total = 0;
    for (int i = 0; i < cpu_count; i++) total += counts[i];
    return total;
}
