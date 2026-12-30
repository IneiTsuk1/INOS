#include <stddef.h>
#include "msi.h"
#include "cpu.h"
#include "lapic.h"
#include "lock.h"

#define PCI_CAP_MSI         0x05
#define PCI_CAP_MSIX        0x11
#define COMMAND_NO_INTX     (1u << 10)
#define MSI_ENABLE          (1u << 16)      /* bit 0 of the control word at +2 */
#define MSI_COUNT_MASK      (7u << 20)      /* how many messages: 0 means one */
#define MSI_64BIT           (1u << 23)
#define MSIX_ENABLE         (1u << 31)
#define MSIX_MASK_ALL       (1u << 30)

struct msix_entry {
    uint32_t address_low, address_high;
    uint32_t data;
    uint32_t control;                       /* bit 0: masked */
};

static struct {
    msi_handler handler;                    /* NULL: none now, and one that comes is late */
    void *context;
    uint32_t owner;                         /* 0: the slot is free */
    int running;                            /* on so many CPUs right now */
} slots[MSI_POOL_SIZE];
static struct lock pool_lock;               /* guards `owner` */

#define NO_DEVICE 1                         /* the owner for msi_take */
static uint32_t owner_of(const struct pci_device *d) {
    return 1u << 31 | (uint32_t)d->bus << 16 | (uint32_t)d->device << 8 | d->function;
}

/* First say that we are here, then look: msi_disable does the reverse. */
void msi_dispatch(int index) {
    __atomic_add_fetch(&slots[index].running, 1, __ATOMIC_SEQ_CST);
    msi_handler handler = __atomic_load_n(&slots[index].handler, __ATOMIC_SEQ_CST);
    if (handler) handler(slots[index].context);
    __atomic_sub_fetch(&slots[index].running, 1, __ATOMIC_RELEASE);
}

static int free_from(int first) {
    int n = 0;
    while (first + n < MSI_POOL_SIZE && slots[first + n].owner == 0) n++;
    return n;
}

/* Up to `count` vectors in a row. Returns the first one's index, and how
   many there are in *count (0: none left). */
static int take_slots(int *count, uint32_t owner, msi_handler handler, void *const *contexts) {
    int first = 0, most = 0;
    lock_acquire(&pool_lock);
    for (int at = 0; at < MSI_POOL_SIZE && most < *count; at++) {
        int n = free_from(at);
        if (n > most) {
            most = n;
            first = at;
        }
    }
    if (*count > most) *count = most;
    for (int i = 0; i < *count; i++) {
        slots[first + i].owner = owner;
        slots[first + i].context = contexts[i];
        __atomic_store_n(&slots[first + i].handler, handler, __ATOMIC_SEQ_CST);
    }
    lock_release(&pool_lock);
    return first;
}

/* The address and data that raise vector `index` on CPU `cpu`. */
static uint32_t message_address(int cpu) { return 0xFEE00000u | (cpus[cpu].lapic_id << 12); }
static uint32_t message_data(int index)  { return (uint32_t)(MSI_POOL_FIRST + index); }

static void intx_off(const struct pci_device *d) {
    uint32_t command = pci_read32(d->bus, d->device, d->function, 0x04) & 0xFFFF;
    pci_write32(d->bus, d->device, d->function, 0x04, command | COMMAND_NO_INTX);
}

static int enable_msix(const struct pci_device *d, uint8_t cap, int wanted, msi_handler handler,
                       void *const *contexts) {
    uint32_t control = pci_read32(d->bus, d->device, d->function, cap);
    uint32_t where = pci_read32(d->bus, d->device, d->function, cap + 4);
    int entries = (int)((control >> 16) & 0x7FF) + 1;
    volatile struct msix_entry *table =
        pci_map_bar(d, (int)(where & 7), where & ~7u, (uint64_t)entries * sizeof(struct msix_entry));
    if (table == NULL) return 0;
    int count = wanted < entries ? wanted : entries;
    int first = take_slots(&count, owner_of(d), handler, contexts);
    if (count == 0) return 0;
    pci_write32(d->bus, d->device, d->function, cap, control | MSIX_ENABLE | MSIX_MASK_ALL);
    for (int i = 0; i < entries; i++) {
        table[i].control = 1;
        if (i >= count) continue;
        table[i].address_low = message_address(i % cpu_count);
        table[i].address_high = 0;
        table[i].data = message_data(first + i);
        table[i].control = 0;
    }
    pci_write32(d->bus, d->device, d->function, cap, (control | MSIX_ENABLE) & ~MSIX_MASK_ALL);
    return count;
}

static int enable_msi(const struct pci_device *d, uint8_t cap, msi_handler handler, void *const *contexts) {
    int count = 1;
    int first = take_slots(&count, owner_of(d), handler, contexts);
    if (count == 0) return 0;
    uint32_t control = pci_read32(d->bus, d->device, d->function, cap);
    pci_write32(d->bus, d->device, d->function, cap + 4, message_address(first % cpu_count));
    uint8_t data_at = cap + 8;
    if (control & MSI_64BIT) {
        pci_write32(d->bus, d->device, d->function, cap + 8, 0);
        data_at = cap + 12;
    }
    pci_write32(d->bus, d->device, d->function, data_at, message_data(first));
    pci_write32(d->bus, d->device, d->function, cap, (control & ~MSI_COUNT_MASK) | MSI_ENABLE);
    return 1;
}

bool msi_take(msi_handler handler, void *context, uint32_t *address, uint32_t *data) {
    int count = 1;
    int first = take_slots(&count, NO_DEVICE, handler, &context);
    if (count == 0) return false;
    *address = message_address(0);
    *data = message_data(first);
    return true;
}

int msi_enable(const struct pci_device *d, int wanted, msi_handler handler, void *const *contexts) {
    int count = 0;
    uint8_t cap = pci_find_capability(d, PCI_CAP_MSIX);
    if (cap) count = enable_msix(d, cap, wanted, handler, contexts);
    if (count == 0 && (cap = pci_find_capability(d, PCI_CAP_MSI)) != 0) {
        count = enable_msi(d, cap, handler, contexts);
    }
    if (count) intx_off(d);
    return count;
}

void msi_disable(const struct pci_device *d) {
    int had = 0;
    for (int i = 0; i < MSI_POOL_SIZE; i++) {
        if (__atomic_load_n(&slots[i].owner, __ATOMIC_ACQUIRE) == owner_of(d)) had++;
    }
    if (had == 0) return;
    uint8_t cap = pci_find_capability(d, PCI_CAP_MSIX);
    if (cap) {
        uint32_t control = pci_read32(d->bus, d->device, d->function, cap);
        pci_write32(d->bus, d->device, d->function, cap, (control | MSIX_MASK_ALL) & ~MSIX_ENABLE);
    }
    cap = pci_find_capability(d, PCI_CAP_MSI);
    if (cap) {
        uint32_t control = pci_read32(d->bus, d->device, d->function, cap);
        pci_write32(d->bus, d->device, d->function, cap, control & ~MSI_ENABLE);
    }
    /* One that is on its way finds no handler. If the vector has a new owner by
       then, that one's handler is called once for nothing, which it must take. */
    for (int i = 0; i < MSI_POOL_SIZE; i++) {
        if (__atomic_load_n(&slots[i].owner, __ATOMIC_ACQUIRE) != owner_of(d)) continue;
        __atomic_store_n(&slots[i].handler, NULL, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&slots[i].running, __ATOMIC_SEQ_CST)) __asm__ volatile ("pause");
        __atomic_store_n(&slots[i].owner, 0, __ATOMIC_RELEASE);
    }
}

int msi_vectors(const struct pci_device *d) {
    int count = 0;
    for (int i = 0; i < MSI_POOL_SIZE; i++) {
        count += __atomic_load_n(&slots[i].owner, __ATOMIC_ACQUIRE) == owner_of(d);
    }
    return count;
}
