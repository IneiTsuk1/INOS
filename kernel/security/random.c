#include "random.h"
#include "../../user/lib/libc/sha256.h"
#include "chacha.h"
#include "cpu.h"
#include "cpu_features.h"
#include "lock.h"
#include "print.h"
#include "refclock.h"
#include "string.h"

#define STRONG_BITS   256
#define GATHER_ROUNDS 3072              /* measurements at boot */
#define BITS_PER      8                 /* so many that differ count as one bit: a careful guess */
#define FOLD_EVERY    64                /* interrupts of a CPU, until they go into the key */
#define RESEED_TSC    (1ull << 38)      /* new numbers from the CPU after so many ticks: about a minute */

static struct lock lock;                /* guards all of these */
LOCK_STATS(random, &lock, "random numbers");
static uint8_t key[CHACHA_KEY];
static uint64_t reseeded;               /* the TSC when the CPU was last asked */
static uint32_t bits;                   /* a low guess of what is in the key, up to STRONG_BITS */
static uint64_t made, mixed;            /* for random_list */
static uint32_t gathered;               /* bits from random_gather */

/* What a CPU's interrupts said since they were last mixed in. */
static struct moments {
    uint64_t mix[4];
    uint32_t count;
} moments[MAX_CPUS];

/* ---- The CPU's own numbers ---------------------------------------------------- */

/* Both set the carry flag when they worked. RDSEED runs dry when several
   CPUs ask at once; RDRAND nearly never fails. */
static bool cpu_random(uint64_t *value) {
    bool ok = false;
    for (int i = 0; cpu_has.rdseed && !ok && i < 10; i++) {
        __asm__ volatile ("rdseed %0" : "=r"(*value), "=@ccc"(ok));
        if (!ok) __asm__ volatile ("pause");
    }
    for (int i = 0; cpu_on.rdrand && !ok && i < 10; i++) {
        __asm__ volatile ("rdrand %0" : "=r"(*value), "=@ccc"(ok));
    }
    /* Some CPUs said "it worked" and gave the same number each time (AMD's,
       after a sleep): such a number is no harm, but it is worth nothing. */
    return ok && *value != 0 && *value != UINT64_MAX;
}

/* memset, which the compiler may not leave out as useless. */
static void wipe(void *p, size_t n) {
    memset(p, 0, n);
    __asm__ volatile ("" : : "r"(p) : "memory");
}

/* ---- The key ------------------------------------------------------------------- */

/* key = SHA-256(key, data). With the lock held. */
static void mix(const void *data, size_t length) {
    struct sha256 hash;
    sha256_init(&hash);
    sha256_update(&hash, key, sizeof(key));
    sha256_update(&hash, data, length);
    sha256_final(&hash, key);
    mixed++;
}

static void credit(uint32_t more) {
    bits = more >= STRONG_BITS - bits ? STRONG_BITS : bits + more;
}

/* With the lock held. */
static void ask_cpu(void) {
    uint64_t seed[5];
    uint64_t last = 0;
    uint32_t good = 0;
    for (int i = 0; i < 4; i++) {
        seed[i] = 0;
        if (cpu_random(&seed[i]) && seed[i] != last) good++;
        last = seed[i];
    }
    seed[4] = reseeded = tsc_now();
    mix(seed, sizeof(seed));
    wipe(seed, sizeof(seed));
    credit(good * 64);
}

void random_init(void) {
    lock_acquire(&lock);
    ask_cpu();
    lock_release(&lock);
}

void random_add(const void *data, size_t length) {
    lock_acquire(&lock);
    mix(data, length);
    lock_release(&lock);
}

/* The TSC and the reference clock have crystals of their own, or the one is
   behind a bus where reading it takes now longer, now shorter. How many TSC
   ticks a reading takes cannot be foretold to the last digit. Only
   measurements whose step differs from the one before count, and only as an
   eighth of a bit each. */
void random_gather(void) {
    static uint64_t times[64];
    if (refclock_name() == NULL) return;
    uint64_t before = tsc_now(), step = 0;
    uint32_t differ = 0;
    for (int i = 0; i < GATHER_ROUNDS; i++) {
        uint64_t clock = refclock_read(), now = tsc_now();
        if (now - before != step) differ++;
        step = now - before;
        before = now;
        times[i % 64] = now ^ clock << 32;
        if (i % 64 == 63) random_add(times, sizeof(times));
    }
    wipe(times, sizeof(times));
    lock_acquire(&lock);
    gathered = differ / BITS_PER;
    credit(gathered);
    lock_release(&lock);
    if (!random_is_strong()) kprintf("random: WARNING: no good source, random numbers may be guessed\n");
}

/* Interrupts are off, and a CPU has its own `moments`: no lock, unless they
   go into the key. */
void random_interrupt(uint64_t vector) {
    struct moments *m = &moments[cpu_current()->index];
    uint64_t *at = &m->mix[m->count % 4];
    *at = (*at << 13 | *at >> 51) ^ tsc_now() ^ vector << 56;
    if (++m->count < FOLD_EVERY || !spin_trylock(&lock)) return;
    mix(m->mix, sizeof(m->mix));
    /* Not credited: on an idle machine they are nearly all the timer's. */
    m->count = 0;
    spin_unlock(&lock);
}

/* ---- Numbers -------------------------------------------------------------------- */

void random_bytes(void *out, size_t length) {
    static const uint8_t nonce[CHACHA_NONCE];
    uint8_t block[CHACHA_BLOCK], *to = out, once[CHACHA_KEY];
    lock_acquire(&lock);
    if (tsc_now() - reseeded > RESEED_TSC) ask_cpu();
    /* The first half of the first block is the next key. The rest, and what
       the old key makes after it, is for whoever asked. */
    chacha20_block(key, 0, nonce, block);
    memcpy(once, key, sizeof(once));
    memcpy(key, block, sizeof(key));
    made += length;
    lock_release(&lock);
    size_t used = CHACHA_KEY;
    for (uint32_t counter = 1; length > 0; counter++) {
        size_t n = CHACHA_BLOCK - used < length ? CHACHA_BLOCK - used : length;
        memcpy(to, block + used, n);
        to += n;
        length -= n;
        used = 0;
        if (length > 0) chacha20_block(once, counter, nonce, block);
    }
    wipe(block, sizeof(block));
    wipe(once, sizeof(once));
}

uint64_t random_u64(void) {
    uint64_t value;
    random_bytes(&value, sizeof(value));
    return value;
}

bool random_is_strong(void) {
    return __atomic_load_n(&bits, __ATOMIC_RELAXED) >= STRONG_BITS;
}

void random_list(void) {
    lock_acquire(&lock);
    uint64_t out = made, in = mixed;
    uint32_t from_clocks = gathered;
    lock_release(&lock);
    kprintf("Random numbers: %s\n", random_is_strong() ? "strong" : "WEAK, they may be guessed");
    kprintf("  the CPU's own:  %s\n", cpu_has.rdseed ? "RDSEED" : cpu_on.rdrand ? "RDRAND" : "none");
    kprintf("  two clocks:     %u bits at boot\n", from_clocks);
    kprintf("  mixed in %lu times, %lu bytes made\n", in, out);
}
