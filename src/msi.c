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
    msi_handler handler;
    void *context;
} slots[MSI_POOL_SIZE];
static int used;
static struct lock pool_lock;

void msi_dispatch(int index) {
    msi_handler handler = __atomic_load_n(&slots[index].handler, __ATOMIC_ACQUIRE);
    if (handler) handler(slots[index].context);
}

/* Up to `count` vectors in a row. Returns the first one's index, and how
   many there are in *count (0: none left). */
static int take_slots(int *count, msi_handler handler, void *const *contexts) {
    lock_acquire(&pool_lock);
    int first = used;
    if (*count > MSI_POOL_SIZE - used) *count = MSI_POOL_SIZE - used;
    for (int i = 0; i < *count; i++) {
        slots[first + i].context = contexts[i];
        __atomic_store_n(&slots[first + i].handler, handler, __ATOMIC_RELEASE);
    }
    used += *count;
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
    int first = take_slots(&count, handler, contexts);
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
    int first = take_slots(&count, handler, contexts);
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
    int first = take_slots(&count, handler, &context);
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
