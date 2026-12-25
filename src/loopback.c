#include "loopback.h"
#include "ip.h"
#include "ipv6.h"
#include "lock.h"
#include "net.h"
#include "random.h"
#include "thread.h"

#define MOST_QUEUED 1024            /* packets: more than TCP's biggest window */

static struct lock queue_lock;
LOCK_STATS(loopback, &queue_lock, "loopback");
static struct packet *first, *last;
static uint32_t queued;
static uint64_t delivered, dropped, reordered;
static uint32_t lose_percent, reorder_percent;
static struct thread *loopback_thread;

static bool chance(uint32_t percent) {
    return percent != 0 && random_u64() % 100 < percent;
}

bool loopback_send(struct packet *p, uint16_t type) {
    p->loopback = p->checksum_ok = true;        /* it does not leave memory: nothing to check */
    p->checksum_start = NULL;
    p->checksum_offset = type;                  /* spare now: which protocol it is */
    p->next = NULL;
    bool lost = chance(lose_percent), overtakes = chance(reorder_percent);
    lock_acquire(&queue_lock);
    if (lost || queued >= MOST_QUEUED || loopback_thread == NULL) {
        dropped++;
        lock_release(&queue_lock);
        packet_free(p);
        return true;                            /* as on a wire: the sender never knows */
    }
    bool was_empty = first == NULL;
    if (overtakes && !was_empty) {
        p->next = first;
        first = p;
        reordered++;
    } else {
        if (was_empty) first = p;
        else last->next = p;
        last = p;
    }
    queued++;
    lock_release(&queue_lock);
    if (was_empty) thread_unblock(loopback_thread);
    return true;
}

static void loopback_main(void *arg) {
    (void)arg;
    for (;;) {
        lock_acquire(&queue_lock);
        struct packet *p = first;               /* all of them at once */
        first = last = NULL;
        queued = 0;
        lock_release(&queue_lock);
        if (p == NULL) {
            thread_block();                     /* until loopback_send */
            continue;
        }
        while (p != NULL) {
            struct packet *next = p->next;
            uint16_t type = p->checksum_offset;
            p->next = NULL;
            delivered++;
            if (type == ETHERTYPE_IPV6) ipv6_receive(p);
            else ip_receive(p);
            p = next;
        }
    }
}

void loopback_init(void) {
    struct thread *t = thread_create_paused("loopback", loopback_main, NULL);
    if (t == NULL) return;
    loopback_thread = t;
    thread_resume(t);
}

void loopback_set_faults(uint32_t lose, uint32_t reorder) {
    lose_percent = lose;
    reorder_percent = reorder;
}

void loopback_counts(uint64_t *packets, uint64_t *lost, uint64_t *overtook) {
    *packets = delivered;
    *lost = dropped;
    *overtook = reordered;
}
