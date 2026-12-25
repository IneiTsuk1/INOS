#include "packet.h"
#include "cpu.h"
#include "ip.h"
#include "lock.h"
#include "memory.h"
#include "pmm.h"
#include "string.h"

_Static_assert(sizeof(struct packet) == 2048, "two packets fill a page");
_Static_assert(__builtin_offsetof(struct packet, buffer) == 64, "the buffer starts on a cache line");

/* Free packets are kept, never given back to the PMM: traffic comes in
   bursts, and they are wanted again soon. Each CPU keeps some of its own,
   so that most calls take no shared lock, like the page allocator. */
#define MOST_PACKETS 4096           /* 8 MiB: more than this only means someone is too slow */
#define CPU_PACKETS  64
#define BATCH        32

static struct {
    struct packet *first;
    int count;
} caches[MAX_CPUS];

static struct lock pool_lock;       /* guards the four below */
LOCK_STATS(packets, &pool_lock, "packets");
static struct packet *pool;
static uint64_t pool_count, total, failed;

/* With pool_lock held: two more, from a new page. */
static bool grow(void) {
    if (total >= MOST_PACKETS) return false;
    uint64_t physical = pmm_alloc_page();
    if (physical == 0) return false;
    struct packet *p = phys_to_virt(physical);
    for (int i = 0; i < 2; i++) {
        p[i].physical = physical + (uint64_t)i * sizeof(*p) + __builtin_offsetof(struct packet, buffer);
        p[i].next = pool;
        pool = &p[i];
    }
    pool_count += 2;
    total += 2;
    return true;
}

static struct packet *take(void) {
    uint64_t flags = interrupts_off();              /* stay on this CPU, alone */
    int cpu = cpu_current()->index;
    if (caches[cpu].count == 0) {
        lock_acquire(&pool_lock);
        while (caches[cpu].count < BATCH && (pool != NULL || grow())) {
            struct packet *p = pool;
            pool = p->next;
            pool_count--;
            p->next = caches[cpu].first;
            caches[cpu].first = p;
            caches[cpu].count++;
        }
        if (caches[cpu].count == 0) failed++;
        lock_release(&pool_lock);
    }
    struct packet *p = caches[cpu].first;
    if (p != NULL) {
        caches[cpu].first = p->next;
        caches[cpu].count--;
    }
    interrupts_restore(flags);
    if (p == NULL) return NULL;
    p->next = NULL;
    p->length = 0;
    p->checksum_start = NULL;
    p->checksum_ok = p->loopback = false;
    return p;
}

struct packet *packet_alloc(void) {
    struct packet *p = take();
    if (p != NULL) p->data = p->buffer + PACKET_HEADROOM;
    return p;
}

struct packet *packet_alloc_receive(void) {
    struct packet *p = take();
    /* 2 bytes in: after the 14 of the Ethernet header, the IP header and
       all its 32-bit fields are aligned. */
    if (p != NULL) p->data = p->buffer + 2;
    return p;
}

void packet_free(struct packet *p) {
    if (p == NULL) return;
    uint64_t flags = interrupts_off();
    int cpu = cpu_current()->index;
    p->next = caches[cpu].first;
    caches[cpu].first = p;
    if (++caches[cpu].count > CPU_PACKETS) {
        lock_acquire(&pool_lock);
        for (int i = 0; i < BATCH; i++) {
            struct packet *back = caches[cpu].first;
            caches[cpu].first = back->next;
            back->next = pool;
            pool = back;
        }
        caches[cpu].count -= BATCH;
        pool_count += BATCH;
        lock_release(&pool_lock);
    }
    interrupts_restore(flags);
}

void packet_finish_checksum(struct packet *p) {
    if (p->checksum_start == NULL) return;
    uint8_t *start = p->checksum_start;
    /* The field holds the pseudo-header's sum already, so adding up
       everything includes it. */
    uint16_t sum = ip_checksum(start, (size_t)(p->data + p->length - start), 0);
    if (sum == 0) sum = 0xFFFF;             /* the same number; for UDP, 0 means "none" */
    memcpy(start + p->checksum_offset, &sum, 2);
    p->checksum_start = NULL;
}

void packet_counts(uint64_t *all, uint64_t *unused, uint64_t *no_memory) {
    lock_acquire(&pool_lock);
    *all = total;
    *unused = pool_count;
    *no_memory = failed;
    lock_release(&pool_lock);
    for (int i = 0; i < cpu_count; i++) *unused += (uint64_t)__atomic_load_n(&caches[i].count, __ATOMIC_RELAXED);
}
