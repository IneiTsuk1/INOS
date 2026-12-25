#include "e1000e.h"
#include "msix.h"
#include "net.h"
#include "pmm.h"
#include "memory.h"
#include "string.h"
#include "lock.h"
#include "timer.h"

/* More of the card's registers (Intel 82574 datasheet, chapter 10). */
#define REG_CTRL   0x0000
#define REG_STATUS 0x0008           /* bit 1: the link is up                */
#define REG_RCTL   0x0100           /* receive control                      */
#define REG_TCTL   0x0400           /* transmit control                     */
#define REG_TIPG   0x0410           /* gaps between frames                  */
#define REG_RDBAL  0x2800           /* receive ring: address (low, high),   */
#define REG_RDBAH  0x2804           /*   length in bytes, head and tail     */
#define REG_RDLEN  0x2808
#define REG_RDH    0x2810
#define REG_RDT    0x2818
#define REG_TDBAL  0x3800           /* the same for the transmit ring       */
#define REG_TDBAH  0x3804
#define REG_TDLEN  0x3808
#define REG_TDH    0x3810
#define REG_TDT    0x3818
#define REG_RAL0   0x5400           /* receive address 0: our MAC address   */
#define REG_RAH0   0x5404

#define CTRL_SLU   (1u << 6)        /* set link up                          */
#define RCTL_EN    (1u << 1)        /* receive enable                       */
#define RCTL_BAM   (1u << 15)       /* accept broadcast frames too          */
#define RCTL_SECRC (1u << 26)       /* strip the CRC; buffer size 00 = 2048 */
#define TCTL_EN    (1u << 1)        /* transmit enable                      */
#define TCTL_PSP   (1u << 3)        /* pad short frames to 64 bytes         */

/* "Legacy" descriptors: the card's original 16-byte format. */
struct rx_desc {
    uint64_t address;               /* physical address of a 2 KiB buffer */
    uint16_t length;                /* filled in by the card              */
    uint16_t checksum;
    uint8_t status;                 /* bit 0, DD: the card is done with it */
    uint8_t errors;
    uint16_t special;
} __attribute__((packed));

struct tx_desc {
    uint64_t address;
    uint16_t length;
    uint8_t cso;
    uint8_t command;                /* EOP, IFCS, RS: see e1000e_send      */
    uint8_t status;                 /* bit 0, DD: sent                     */
    uint8_t css;
    uint16_t special;
} __attribute__((packed));

#define RING_SIZE  32               /* descriptors in each ring: 512 bytes */
#define BUFFER_SIZE 2048
#define DESC_DONE  0x01
#define TX_EOP     0x01             /* end of packet: this is the last piece */
#define TX_IFCS    0x02             /* insert the CRC                        */
#define TX_RS      0x08             /* report status: set DD when sent       */

static volatile uint32_t *regs;
static volatile struct rx_desc *rx_ring;
static volatile struct tx_desc *tx_ring;
static uint8_t *rx_buffers[RING_SIZE], *tx_buffers[RING_SIZE];
static uint32_t rx_next;            /* the next descriptor the card fills   */
static uint32_t tx_next;            /* the next descriptor we fill          */
static struct lock tx_lock;
LOCK_STATS(e1000e_tx, &tx_lock, "e1000e send");
static uint64_t sent, received, dropped;

static uint32_t reg_read(uint32_t reg) { return regs[reg / 4]; }
static void reg_write(uint32_t reg, uint32_t value) { regs[reg / 4] = value; }

/* A frame of memory for the card: its physical address, and where the
   kernel can reach it. */
static uint64_t dma_frame(void **virt) {
    uint64_t phys = pmm_alloc_page();
    if (phys == 0) return 0;
    *virt = phys_to_virt(phys);
    memset(*virt, 0, PAGE_SIZE);
    return phys;
}

/* Two 2 KiB buffers fit in a page. */
static bool make_buffers(uint8_t **buffers, volatile uint64_t *addresses, size_t stride) {
    for (int i = 0; i < RING_SIZE; i += 2) {
        void *page;
        uint64_t phys = dma_frame(&page);
        if (phys == 0) return false;
        for (int j = 0; j < 2; j++) {
            buffers[i + j] = (uint8_t *)page + j * BUFFER_SIZE;
            *(volatile uint64_t *)((volatile uint8_t *)addresses + (i + j) * stride) =
                phys + j * BUFFER_SIZE;
        }
    }
    return true;
}

bool e1000e_init(void) {
    regs = msix_card_registers();
    if (regs == NULL) return false;

    void *ring = NULL;
    uint64_t rx_phys = dma_frame(&ring);
    rx_ring = ring;
    uint64_t tx_phys = dma_frame(&ring);
    tx_ring = ring;
    if (rx_phys == 0 || tx_phys == 0) return false;
    if (!make_buffers(rx_buffers, &rx_ring[0].address, sizeof(struct rx_desc)) ||
        !make_buffers(tx_buffers, &tx_ring[0].address, sizeof(struct tx_desc))) return false;

    reg_write(REG_CTRL, reg_read(REG_CTRL) | CTRL_SLU);

    /* Receive: the card owns every descriptor from head up to, but not
       including, tail. Giving it all but one leaves head == tail meaning
       "empty", never "full". */
    reg_write(REG_RDBAL, (uint32_t)rx_phys);
    reg_write(REG_RDBAH, (uint32_t)(rx_phys >> 32));
    reg_write(REG_RDLEN, RING_SIZE * sizeof(struct rx_desc));
    reg_write(REG_RDH, 0);
    reg_write(REG_RDT, RING_SIZE - 1);
    rx_next = 0;
    reg_write(REG_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);

    /* Transmit: empty, head == tail. We add frames at the tail. */
    reg_write(REG_TDBAL, (uint32_t)tx_phys);
    reg_write(REG_TDBAH, (uint32_t)(tx_phys >> 32));
    reg_write(REG_TDLEN, RING_SIZE * sizeof(struct tx_desc));
    reg_write(REG_TDH, 0);
    reg_write(REG_TDT, 0);
    tx_next = 0;
    for (int i = 0; i < RING_SIZE; i++) tx_ring[i].status = DESC_DONE;   /* all free */
    /* Collision threshold 15 and distance 63 (bits 4-11 and 12-21) only
       matter on half-duplex links, but the datasheet asks for them. */
    reg_write(REG_TCTL, TCTL_EN | TCTL_PSP | (15u << 4) | (63u << 12));
    /* Gaps between frames: Linux's e1000e uses 8, 8 and 6 on copper. */
    reg_write(REG_TIPG, 8 | (8u << 10) | (6u << 20));
    return true;
}

bool e1000e_present(void) {
    return regs != NULL && rx_ring != NULL;
}

bool e1000e_link_up(void) {
    return (reg_read(REG_STATUS) & 2) != 0;
}

void e1000e_mac(uint8_t mac[6]) {
    uint32_t low = reg_read(REG_RAL0), high = reg_read(REG_RAH0);
    for (int i = 0; i < 4; i++) mac[i] = low >> (8 * i);
    mac[4] = high;
    mac[5] = high >> 8;
}

bool e1000e_send(const void *frame, size_t length) {
    if (!e1000e_present() || length > FRAME_MAX) return false;
    lock_acquire(&tx_lock);
    volatile struct tx_desc *d = &tx_ring[tx_next];
    if (!(d->status & DESC_DONE)) {             /* the card has not sent it yet: full */
        lock_release(&tx_lock);
        dropped++;
        return false;
    }
    memcpy(tx_buffers[tx_next], frame, length);
    d->length = length;
    d->command = TX_EOP | TX_IFCS | TX_RS;
    d->status = 0;
    tx_next = (tx_next + 1) % RING_SIZE;
    /* Make sure the card sees the descriptor before the new tail. */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    reg_write(REG_TDT, tx_next);                /* "there is more to send" */
    sent++;
    lock_release(&tx_lock);
    return true;
}

int e1000e_receive(void (*deliver)(const uint8_t *frame, size_t length)) {
    if (!e1000e_present()) return 0;
    int count = 0;
    /* Only the net thread calls this, so no lock. */
    while (rx_ring[rx_next].status & DESC_DONE) {
        volatile struct rx_desc *d = &rx_ring[rx_next];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);    /* read the length after DD */
        if (d->errors == 0 && d->length <= FRAME_MAX) {
            deliver(rx_buffers[rx_next], d->length);
            received++;
        } else {
            dropped++;
        }
        d->status = 0;
        /* Give the buffer back: it becomes the new tail, one behind rx_next. */
        reg_write(REG_RDT, rx_next);
        rx_next = (rx_next + 1) % RING_SIZE;
        count++;
    }
    return count;
}

void e1000e_receive_interrupt(void) {
    net_wake();                     /* let the net thread do the work */
}

void e1000e_counts(uint64_t *s, uint64_t *r, uint64_t *d) {
    *s = sent;
    *r = received;
    *d = dropped;
}
