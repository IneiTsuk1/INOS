/* heap test: misuse the heap in every way it promises to notice, on memory
   of our own, and see that it does (heapdebug.h). */
#include "heap.h"
#include "heap_internal.h"
#include "heapdebug.h"
#include "ksyms.h"
#include "memory.h"
#include "print.h"
#include "string.h"

static int checks, failures;

static void check(const char *what, bool ok) {
    checks++;
    if (!ok) failures++;
    kprintf("heap test: %s: %s\n", what, ok ? "ok" : "NOT FOUND");
}

/* A pointer the compiler and its analyzer know nothing about: what comes
   next is wrong, and must not be optimised or warned away. */
static volatile uint8_t *hidden(void *p) {
    __asm__ volatile ("" : "+r"(p));
    return p;
}

#define KIND(k) (1u << (k))

/* Was the last thing reported one of `kinds`, about `address`? */
static void expect(const char *what, unsigned kinds, uint64_t address) {
    struct heap_error e = heap_last_error();
    bool found = heap_error_count() > 0 && e.address == address && (KIND(e.kind) & kinds);
    if (found) heap_errors_expected(1);
    check(what, found);
}

static void free_twice(const char *what, size_t size, unsigned kinds) {
    void *p = kmalloc(size);
    if (p == NULL) return check(what, false);
    void *again = (void *)hidden(p);
    uint64_t address = (uint64_t)p;
    kfree(p);
    kfree(again);
    expect(what, kinds, address);
}

/* kfree(p + 16) must be refused, and leave p as it is. */
static void free_inside(const char *what, size_t size) {
    uint8_t *p = kmalloc(size);
    if (p == NULL) return check(what, false);
    memset(p, 0x11, size);
    uint64_t middle = (uint64_t)p + 16;
    kfree((void *)hidden((void *)middle));
    expect(what, KIND(HEAP_INVALID_FREE), middle);
    kfree(p);
}

/* A free object's link to the next is written over, as a use after free
   does: the next one to follow it must notice. */
static void broken_link(void) {
    enum { MANY = 96 };
    void *held[MANY];
    void *victim = NULL;
    size_t room;
    int n = 0;
    while (n < MANY && (held[n] = heap_raw_alloc(SLAB_MAX_SIZE, false, &room)) != NULL) n++;
    for (int i = 0; i < n && !victim; i++) {
        for (int j = 0; j < i && !victim; j++) {
            if (held[i] == NULL || held[j] == NULL ||
                align_down((uint64_t)held[i]) != align_down((uint64_t)held[j])) continue;
            void *p = held[i];
            held[i] = NULL;
            heap_raw_free(p, 0);
            slab_flush();                       /* out of the CPUs' magazines, onto the page's list */
            if (slab_damage_link(p)) victim = p;
        }
    }
    /* Whoever takes objects from that page finds it: we, or another thread. */
    uint64_t before = heap_error_count();
    void *more[MANY];
    int m = 0;
    while (victim && m < MANY && heap_error_count() == before) {
        more[m] = heap_raw_alloc(SLAB_MAX_SIZE, false, &room);
        if (more[m++] == NULL) break;
    }
    expect("a free list written over", KIND(HEAP_CORRUPT), (uint64_t)victim);
    for (int i = 0; i < m; i++) if (more[i]) heap_raw_free(more[i], 0);
    for (int i = 0; i < n; i++) if (held[i]) heap_raw_free(held[i], 0);
}

/* Write a byte `offset` from the start of a new allocation, and see that kfree
   finds it; or, with `check_now`, heap_check, and then put it right. */
static void write_outside(const char *what, size_t size, int64_t offset,
                          enum heap_error_kind kind, bool check_now) {
    uint8_t *p = kmalloc(size);
    if (p == NULL) return check(what, false);
    volatile uint8_t *q = hidden(p);
    uint64_t address = (uint64_t)p;
    uint8_t was = q[offset];
    q[offset] = (uint8_t)~was;
    if (check_now) {
        heapdebug_check();
        q[offset] = was;
    } else {
        kfree(p);
    }
    struct heap_error e = heap_last_error();
    if (e.offset != offset) e.kind = HEAP_CORRUPT;      /* found, but in the wrong place */
    expect(what, e.kind == kind ? KIND(kind) : 0, address);
    if (check_now) kfree(p);
}

static void write_after_free(void) {
    uint8_t *p = kmalloc(200);
    if (p == NULL) return check("a write after kfree", false);
    volatile uint8_t *q = hidden(p);
    uint64_t address = (uint64_t)p;
    kfree(p);
    q[77] = 1;
    heapdebug_check();
    expect("a write after kfree", heap_last_error().offset == 77 ? KIND(HEAP_USE_AFTER_FREE) : 0,
           address);
}

/* The leak: its name is what the report must say. */
static __attribute__((noinline)) void *forgetful_function(void) {
    void *p = kmalloc(40);
    if (p) memset(p, 0, 40);
    return p;
}

static void leaks(void) {
    enum { SITES = 64, LEAKED = 3 };
    struct heapdebug_stats s;
    heapdebug_get_stats(&s);
    void *lost[LEAKED];
    for (int i = 0; i < LEAKED; i++) lost[i] = forgetful_function();
    struct heap_site *sites = kmalloc(SITES * sizeof(*sites));
    int n = sites ? heapdebug_sites(s.made, sites, SITES) : 0;
    bool found = false;
    for (int i = 0; i < n; i++) {
        const char *name = ksyms_lookup(sites[i].caller - 1, NULL, NULL);
        if (name && strcmp(name, "forgetful_function") == 0) {
            found = sites[i].count == LEAKED && sites[i].bytes == LEAKED * 40;
        }
    }
    kfree(sites);
    for (int i = 0; i < LEAKED; i++) kfree(lost[i]);
    check("a leak, by the function that made it", found);
}

static void new_memory_is_filled(void) {
    uint8_t *p = kmalloc(100);
    if (p == NULL) return check("new memory is not zeros", false);
    volatile uint8_t *q = hidden(p);
    bool ok = true;
    for (int i = 0; i < 100; i++) ok = ok && q[i] == 0xA5;
    kfree(p);
    check("new memory is not zeros", ok);
}

/* In the first-fit heap every thread takes the first hole that is large enough.
   Between our two frees that must not be the block in question: the second one
   would take it away from whoever has it now. So there is a larger hole before
   it, and it does not merge with the free memory around it. */
static void free_twice_first_fit(unsigned kinds) {
    void *hole = kmalloc(4096), *before = kmalloc(16), *p = kmalloc(48), *after = kmalloc(16);
    kfree(hole);
    if (p == NULL || before == NULL || after == NULL) check("a double free (first-fit heap)", false);
    else {
        void *again = (void *)hidden(p);
        uint64_t address = (uint64_t)p;
        kfree(p);
        p = NULL;
        kfree(again);
        expect("a double free (first-fit heap)", kinds, address);
    }
    kfree(p);
    kfree(before);
    kfree(after);
}

bool heap_selftest(void) {
    checks = failures = 0;
    static int not_from_kmalloc;
    kprintf("These mistakes are made on purpose; each is reported.\n");

    free_twice("a double free (slab)", 48, KIND(HEAP_DOUBLE_FREE));
    /* Without records, an area that is gone is just not there. */
    unsigned gone = KIND(HEAP_DOUBLE_FREE) | (heapdebug_on ? 0 : KIND(HEAP_INVALID_FREE));
    free_twice("a double free (vmalloc)", 20000, gone);
    free_inside("a free of the middle (slab)", 64);
    free_inside("a free of the middle (vmalloc)", 20000);
    kfree((void *)hidden(&not_from_kmalloc));
    expect("a free of a variable", KIND(HEAP_INVALID_FREE), (uint64_t)&not_from_kmalloc);
    broken_link();

    bool slabs = slab_enabled();
    slab_enable(false);
    free_twice_first_fit(gone);
    free_inside("a free of the middle (first-fit heap)", 64);
    slab_enable(slabs);

    if (heapdebug_on) {
        write_outside("an overrun, by kfree", 24, 24, HEAP_OVERRUN, false);
        write_outside("an overrun, by heap check", 24, 30, HEAP_OVERRUN, true);
        write_outside("an overrun of pages", 5000, 5000, HEAP_OVERRUN, false);
        write_outside("an underrun", 24, -1, HEAP_UNDERRUN, false);
        write_after_free();
        new_memory_is_filled();
        leaks();
    }
    kprintf("heap test: %d of %d mistakes found%s\n", checks - failures, checks,
            heapdebug_on ? "" : " (more with heapdebug)");
    return failures == 0;
}
