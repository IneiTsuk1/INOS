/* The heap's error reports, and its debug mode (heapdebug.h).

   In debug mode an allocation looks like this in its slab object:

       | 16 bytes of canary | the caller's bytes | canary to the end |

   and one above 992 bytes starts at a page of its own, with a canary from
   its end to the end of its last page, and an unmapped page on both sides.

   The records are kept apart from the memory they describe, in a hash table
   by address: an overrun cannot damage the record that says whose it was. */
#include "heapdebug.h"
#include "heap_internal.h"
#include "ksyms.h"
#include "lock.h"
#include "memory.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

/* ---- Reports --------------------------------------------------------------- */

/* Reports wait here until they can be printed. */
#define PENDING_MAX 8
static struct heap_error pending[PENDING_MAX];
static int pending_first, pending_count;
static struct heap_error last_error;
static uint64_t error_count;
static struct lock report_lock;

/* "function+0x12" for a return address, or the address. */
static void heap_print_caller(const char *label, uint64_t address) {
    if (address == 0) return;
    /* The return address may be the next function's first byte, if the call
       was the last thing in its own: look the call itself up. */
    uint64_t offset;
    const char *name = ksyms_lookup(address - 1, NULL, &offset);
    if (name) kprintf_error("[HEAP] %s: %s()+0x%lx\n", label, name, offset + 1);
    else kprintf_error("[HEAP] %s: %p\n", label, (void *)address);
}

static void print_error(const struct heap_error *e) {
    static const char *const names[] = {
        [HEAP_INVALID_FREE] = "Invalid free: no allocation starts there",
        [HEAP_DOUBLE_FREE] = "Double free",
        [HEAP_OVERRUN] = "Buffer overrun: written past the end",
        [HEAP_UNDERRUN] = "Buffer underrun: written before the start",
        [HEAP_USE_AFTER_FREE] = "Use after free: written to after it was freed",
        [HEAP_CORRUPT] = "The allocator's own data is damaged (written to after a free, or an overrun)",
    };
    kprintf_error("\n[HEAP] WARNING: %s\n", names[e->kind]);
    kprintf_error("[HEAP] Address: %p\n", (void *)e->address);
    if (e->size) kprintf_error("[HEAP] Allocated: %lu bytes\n", e->size);
    if (e->kind == HEAP_OVERRUN || e->kind == HEAP_UNDERRUN || e->kind == HEAP_USE_AFTER_FREE) {
        kprintf_error("[HEAP] First wrong byte: %ld from its start\n", e->offset);
    }
    if (e->inside) kprintf_error("[HEAP] That is %lu bytes into the allocation at %p\n",
                                 e->address - e->inside, (void *)e->inside);
    heap_print_caller("Allocated by", e->allocated_by);
    heap_print_caller("Freed by", e->freed_by);
    heap_print_caller("Found by", e->found_by);
    kprintf_error("[HEAP] Thread: %d (%s)\n", e->thread, e->thread_name);
    if (!heapdebug_on) kprintf_error("[HEAP] Boot with heapdebug to see who allocated and freed it\n");
}

void heap_report_pending(void) {
    /* Someone is printing. If that is this CPU, waiting for it would never
       end (a captured line grows with kmalloc): the next call prints. */
    while (__atomic_load_n(&pending_count, __ATOMIC_RELAXED) > 0 && !print_busy()) {
        lock_acquire(&report_lock);
        bool any = pending_count > 0;
        struct heap_error e;
        if (any) {
            e = pending[pending_first];
            pending_first = (pending_first + 1) % PENDING_MAX;
            pending_count--;
        }
        lock_release(&report_lock);
        if (!any) return;
        print_error(&e);
    }
}

void heap_report(const struct heap_error *e) {
    struct heap_error full = *e;
    struct thread *t = thread_current();
    if (t) {
        full.thread = t->id;
        memcpy(full.thread_name, t->name, sizeof(full.thread_name));
    } else {
        memcpy(full.thread_name, "boot", 5);
    }
    lock_acquire(&report_lock);
    error_count++;
    last_error = full;
    if (pending_count < PENDING_MAX) {          /* more are counted, not printed */
        pending[(pending_first + pending_count) % PENDING_MAX] = full;
        pending_count++;
    }
    lock_release(&report_lock);
    heap_report_pending();
}

uint64_t heap_error_count(void) {
    return __atomic_load_n(&error_count, __ATOMIC_RELAXED);
}

struct heap_error heap_last_error(void) {
    lock_acquire(&report_lock);
    struct heap_error e = last_error;
    lock_release(&report_lock);
    return e;
}

void heap_errors_expected(uint64_t n) {
    lock_acquire(&report_lock);
    error_count -= n;
    lock_release(&report_lock);
}

/* ---- Records --------------------------------------------------------------- */

#define FILL_NEW   0xA5             /* what kmalloc's memory holds at first */
#define FILL_FREED 0x6B             /* what freed memory holds              */
#define FRONT      16               /* canary bytes before an allocation    */
#define BACK_MIN   16               /* and at least this many after it      */
#define SLAB_MOST  (SLAB_MAX_SIZE - FRONT - BACK_MIN)

enum record_state {
    LIVE,
    FREEING,                        /* kfree is at work on it: hands off */
    QUARANTINED,
};

struct record {
    uint64_t address;               /* what kmalloc returned               */
    uint64_t size;                  /* what was asked for                  */
    uint64_t room;                  /* bytes from address to the very end  */
    uint64_t number;                /* its place among all allocations     */
    uint64_t tick;                  /* when                                */
    uint64_t allocated_by, freed_by;
    int thread;                     /* who asked                           */
    uint8_t state;
    bool pages;                     /* from vmalloc: no canary in front    */
    bool reported;                  /* damaged, and that was said already  */
    struct record *next;            /* in its bucket, or the free list     */
    struct record *quarantine_next;
};

#define BUCKETS 4096
#define QUARANTINE_OBJECTS 512
#define QUARANTINE_BYTES   (256 * 1024)
#define HISTORY 256

bool heapdebug_on;
/* One lock for all of it: this mode is for finding faults, not for speed. */
static struct lock debug_lock;
LOCK_STATS(heapdebug, &debug_lock, "heap debug");
static struct record *buckets[BUCKETS];
static struct record *free_records;
static struct record *quarantine_first, *quarantine_last;
static struct heapdebug_stats stats;

/* The last allocations that are really gone, for "freed before by". */
struct past {
    uint64_t address, size, allocated_by, freed_by;
};
static struct past history[HISTORY];
static uint32_t history_next;

static uint32_t bucket_of(uint64_t address) {
    return (uint32_t)((address >> 4) * 0x9E3779B97F4A7C15ull >> 52);    /* 12 bits */
}

/* These four want debug_lock held. */
static struct record *record_find(uint64_t address) {
    struct record *r = buckets[bucket_of(address)];
    while (r && r->address != address) r = r->next;
    return r;
}

static struct record *record_new(void) {
    if (free_records == NULL) {
        uint64_t frame = pmm_alloc_page();
        if (frame == 0) return NULL;
        struct record *all = phys_to_virt(frame);
        for (size_t i = 0; i < PAGE_SIZE / sizeof(*all); i++) {
            all[i].next = free_records;
            free_records = &all[i];
        }
        stats.record_pages++;
    }
    struct record *r = free_records;
    free_records = r->next;
    return r;
}

static void record_remove(struct record *r) {
    struct record **link = &buckets[bucket_of(r->address)];
    while (*link != r) link = &(*link)->next;
    *link = r->next;
    history[history_next] = (struct past){ r->address, r->size, r->allocated_by, r->freed_by };
    history_next = (history_next + 1) % HISTORY;
    r->next = free_records;
    free_records = r;
}

/* The newest allocation that ended and held `address`. */
static const struct past *history_find(uint64_t address, bool start_only) {
    for (uint32_t i = 1; i <= HISTORY; i++) {
        const struct past *h = &history[(history_next + HISTORY - i) % HISTORY];
        if (h->address == address) return h;
        if (!start_only && address > h->address && address - h->address < h->size) return h;
    }
    return NULL;
}

/* ---- Canaries and fills ------------------------------------------------------ */

static uint8_t canary_byte(uint64_t at) {
    return (uint8_t)((heap_secret ^ at >> 3) >> (at % 8 * 8));
}

static void canary_write(uint64_t from, uint64_t to) {
    for (uint64_t a = from; a < to; a++) *(uint8_t *)a = canary_byte(a);
}

/* The first byte in [from, to) that is no longer right, or 0. */
static uint64_t canary_damage(uint64_t from, uint64_t to) {
    for (uint64_t a = from; a < to; a++) {
        if (*(const uint8_t *)a != canary_byte(a)) return a;
    }
    return 0;
}

static void describe(struct heap_error *e, const struct record *r) {
    e->address = r->address;
    e->size = r->size;
    e->allocated_by = r->allocated_by;
    e->freed_by = r->freed_by;
}

/* Is what lies around a live allocation, or in a freed one, as we left it?
   If not, fill in the error. */
static bool record_damaged(const struct record *r, struct heap_error *e) {
    uint64_t start = r->address, end = start + r->size, wrong = 0;
    if (r->state == QUARANTINED) {
        for (uint64_t a = start; a < start + r->room && !wrong; a++) {
            if (*(const uint8_t *)a != FILL_FREED) wrong = a;
        }
        e->kind = HEAP_USE_AFTER_FREE;
    } else if ((wrong = canary_damage(end, start + r->room)) != 0) {
        e->kind = HEAP_OVERRUN;
    } else if (!r->pages && (wrong = canary_damage(start - FRONT, start)) != 0) {
        e->kind = HEAP_UNDERRUN;
    }
    if (wrong == 0) return false;
    describe(e, r);
    e->offset = (int64_t)(wrong - start);
    return true;
}

/* ---- Quarantine --------------------------------------------------------------- */

/* Let the oldest object in quarantine go, if there are more than `keep`
   objects or `keep_bytes`. False if there was no need. */
static bool quarantine_release(uint64_t keep, uint64_t keep_bytes, uint64_t caller) {
    struct heap_error e = { .found_by = caller };
    lock_acquire(&debug_lock);
    struct record *r = quarantine_first;
    if (r == NULL || (stats.quarantined <= keep && stats.quarantined_bytes <= keep_bytes)) {
        lock_release(&debug_lock);
        return false;
    }
    quarantine_first = r->quarantine_next;
    if (quarantine_first == NULL) quarantine_last = NULL;
    stats.quarantined--;
    stats.quarantined_bytes -= FRONT + r->room;
    bool damaged = !r->reported && record_damaged(r, &e);
    void *base = (void *)(r->address - FRONT);
    /* Before the memory goes back: from then on the address can be new again. */
    record_remove(r);
    lock_release(&debug_lock);
    heap_raw_free(base, caller);
    if (damaged) heap_report(&e);
    return true;
}

void heapdebug_flush(void) {
    while (quarantine_release(0, 0, (uint64_t)__builtin_return_address(0))) { }
}

/* ---- kmalloc and kfree ----------------------------------------------------------- */

void heapdebug_init(void) {
    heapdebug_on = true;
    kprintf("Heap: debug mode: canaries, poison, quarantine and a record of every allocation\n");
}

void *heapdebug_alloc(size_t size, uint64_t caller, bool pages) {
    heap_report_pending();
    if (size == 0 || size > SIZE_MAX - PAGE_SIZE) return NULL;
    if (size > SLAB_MOST) pages = true;
    size_t extra = pages ? 0 : FRONT + BACK_MIN, room;
    uint8_t *base = heap_raw_alloc(size + extra, pages, &room);
    if (base == NULL) {                         /* the quarantine is memory too */
        while (quarantine_release(0, 0, caller)) { }
        base = heap_raw_alloc(size + extra, pages, &room);
        if (base == NULL) return NULL;
    }
    uint8_t *p = pages ? base : base + FRONT;
    if (!pages) {
        canary_write((uint64_t)base, (uint64_t)p);
        room -= FRONT;
    }
    memset(p, FILL_NEW, size);
    canary_write((uint64_t)p + size, (uint64_t)p + room);

    struct thread *t = thread_current();
    lock_acquire(&debug_lock);
    struct record *r = record_new();
    if (r) {
        struct record **bucket = &buckets[bucket_of((uint64_t)p)];
        *r = (struct record){
            .address = (uint64_t)p, .size = size, .room = room, .number = stats.made++,
            .tick = timer_ticks(), .allocated_by = caller, .thread = t ? t->id : 0,
            .state = LIVE, .pages = pages, .next = *bucket,
        };
        *bucket = r;
        stats.live++;
        stats.live_bytes += size;
        if (stats.live_bytes > stats.peak_bytes) stats.peak_bytes = stats.live_bytes;
    }
    lock_release(&debug_lock);
    if (r == NULL) {
        heap_raw_free(base, caller);
        return NULL;
    }
    return p;
}

/* kfree was given something that is not a live allocation: what is it? */
static void report_bad_free(uint64_t address, uint64_t caller) {
    struct heap_error e = { .kind = HEAP_INVALID_FREE, .address = address, .found_by = caller };
    lock_acquire(&debug_lock);
    const struct record *r = record_find(address);
    const struct past *h = r ? NULL : history_find(address, true);
    if (r) {
        e.kind = HEAP_DOUBLE_FREE;
        describe(&e, r);
    } else if (h) {
        e.kind = HEAP_DOUBLE_FREE;
        e.size = h->size;
        e.allocated_by = h->allocated_by;
        e.freed_by = h->freed_by;
    }
    /* A pointer into the middle of one is a common mistake. */
    for (int b = 0; b < BUCKETS && e.kind == HEAP_INVALID_FREE && !e.inside; b++) {
        for (r = buckets[b]; r; r = r->next) {
            if (address <= r->address || address - r->address >= r->size) continue;
            e.inside = r->address;
            e.size = r->size;
            e.allocated_by = r->allocated_by;
            e.freed_by = r->freed_by;
        }
    }
    lock_release(&debug_lock);
    heap_report(&e);
}

void heapdebug_free(void *pointer, uint64_t caller) {
    heap_report_pending();
    uint64_t address = (uint64_t)pointer;
    struct heap_error e = { .found_by = caller };
    lock_acquire(&debug_lock);
    struct record *r = record_find(address);
    if (r == NULL || r->state != LIVE) {
        lock_release(&debug_lock);
        report_bad_free(address, caller);
        return;
    }
    bool damaged = !r->reported && record_damaged(r, &e);
    r->state = FREEING;                         /* it is ours from here on */
    r->freed_by = caller;
    r->reported = false;
    stats.live--;
    stats.live_bytes -= r->size;
    bool pages = r->pages;
    if (pages) record_remove(r);                /* unmapping it is the quarantine */
    lock_release(&debug_lock);

    if (damaged) heap_report(&e);
    if (pages) {
        heap_raw_free(pointer, caller);
        return;
    }
    memset(pointer, FILL_FREED, r->room);
    lock_acquire(&debug_lock);
    r->state = QUARANTINED;
    r->quarantine_next = NULL;
    if (quarantine_last) quarantine_last->quarantine_next = r;
    else quarantine_first = r;
    quarantine_last = r;
    stats.quarantined++;
    stats.quarantined_bytes += FRONT + r->room;
    lock_release(&debug_lock);
    while (quarantine_release(QUARANTINE_OBJECTS, QUARANTINE_BYTES, caller)) { }
}

/* ---- Looking at it all --------------------------------------------------------------- */

uint64_t heapdebug_check(void) {
    uint64_t errors = 0;
    for (int b = 0; b < BUCKETS; b++) {
        /* A bucket at a time, so that the others are not kept waiting; and
           after each error again, because it is printed without the lock. */
        for (bool again = true; again; ) {
            struct heap_error e = { .found_by = (uint64_t)__builtin_return_address(0) };
            again = false;
            lock_acquire(&debug_lock);
            for (struct record *r = buckets[b]; r && !again; r = r->next) {
                if (r->state == FREEING || r->reported || !record_damaged(r, &e)) continue;
                r->reported = again = true;
            }
            lock_release(&debug_lock);
            if (again) {
                heap_report(&e);
                errors++;
            }
        }
    }
    return errors;
}

void heapdebug_get_stats(struct heapdebug_stats *out) {
    lock_acquire(&debug_lock);
    *out = stats;
    lock_release(&debug_lock);
}

int heapdebug_sites(uint64_t since, struct heap_site *out, int max) {
    int n = 0;
    for (int b = 0; b < BUCKETS; b++) {
        lock_acquire(&debug_lock);
        for (const struct record *r = buckets[b]; r; r = r->next) {
            if (r->state != LIVE || r->number < since) continue;
            int i = 0;
            while (i < n && out[i].caller != r->allocated_by) i++;
            if (i == max) continue;
            if (i == n) out[n++] = (struct heap_site){ r->allocated_by, 0, 0, r->tick };
            out[i].count++;
            out[i].bytes += r->size;
            if (r->tick < out[i].oldest_tick) out[i].oldest_tick = r->tick;
        }
        lock_release(&debug_lock);
    }
    for (int i = 1; i < n; i++) {               /* insertion sort, the biggest first */
        struct heap_site s = out[i];
        int k = i;
        for (; k > 0 && out[k - 1].bytes < s.bytes; k--) out[k] = out[k - 1];
        out[k] = s;
    }
    return n;
}

bool heapdebug_describe(uint64_t address) {
    struct record found = { .address = 0 };
    lock_acquire(&debug_lock);
    for (int b = 0; b < BUCKETS && !found.address; b++) {
        for (const struct record *r = buckets[b]; r; r = r->next) {
            if (address >= r->address && address - r->address < r->room) found = *r;
        }
    }
    const struct past *h = found.address ? NULL : history_find(address, false);
    bool freed = h != NULL || found.state != LIVE;
    if (h) found = (struct record){ .address = h->address, .size = h->size,
                                    .allocated_by = h->allocated_by, .freed_by = h->freed_by };
    lock_release(&debug_lock);
    if (found.address == 0) return false;
    kprintf_error("[HEAP] Address: %p, %s\n", (void *)found.address, freed ? "freed" : "in use");
    kprintf_error("[HEAP] Allocated: %lu bytes\n", found.size);
    heap_print_caller("Allocated by", found.allocated_by);
    heap_print_caller("Freed by", found.freed_by);
    if (!h) kprintf_error("[HEAP] Thread: %d, %lu seconds ago\n", found.thread,
                          (timer_ticks() - found.tick) / 100);
    return true;
}
