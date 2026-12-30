#include "cpupower.h"
#include "cmdline.h"
#include "cpu.h"
#include "cpu_features.h"
#include "msr.h"
#include "mutex.h"
#include "print.h"
#include "smpcall.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"

/* Intel, from Skylake (2015) on: "hardware-controlled performance states", HWP. */
#define MSR_PM_ENABLE        0x770      /* bit 0; it cannot be switched off again */
#define MSR_HWP_CAPABILITIES 0x771      /* bits 0-7: the highest level, 24-31: the lowest */
#define MSR_HWP_REQUEST      0x774      /* the lowest and highest allowed, then */
#define HWP_PREFERENCE_SHIFT 24         /*   what matters: 0 speed, 255 power */
#define LEAF6_HWP            (1u << 7)
#define LEAF6_HWP_PREFERENCE (1u << 10)
/* Without a preference in the request, the older register that asks the same. */
#define MSR_ENERGY_BIAS      0x1B0      /* 0: speed, 15: power */
#define LEAF6C_ENERGY_BIAS   (1u << 3)

/* Intel before that: a multiple of the bus clock, about 100 MHz ("SpeedStep"). */
#define MSR_PLATFORM_INFO    0xCE       /* bits 8-15: the rated multiple, 40-47: the lowest */
#define MSR_PERF_CTL         0x199      /* bits 8-15: the multiple we want */
#define MSR_MISC_ENABLE      0x1A0
#define MISC_NO_TURBO        (1ull << 38)
#define MSR_TURBO_LIMIT      0x1AD      /* bits 0-7: the highest multiple, for one busy core */
#define LEAF6_TURBO          (1u << 1)

/* AMD, from Zen (2017) on: up to 8 "P-states", 0 the fastest. */
#define MSR_PSTATE_LIMIT     0xC0010061 /* bits 0-2: the fastest allowed, 4-6: the slowest there is */
#define MSR_PSTATE_CONTROL   0xC0010062
#define MSR_PSTATE_0         0xC0010064 /* what each one is; bit 63: it exists */

#define MSR_MPERF            0xE7       /* counts at the rated speed while the CPU runs, */
#define MSR_APERF            0xE8       /*   and this one at the real speed */
#define LEAF6C_APERF         (1u << 0)
#define LEAF6_TIMER_RUNS_ON  (1u << 2)  /* the local APIC timer, in every idle state */

#define LOOK_MS 100                     /* how often the thread chooses */

/* Levels: the higher, the faster. For SpeedStep the multiple itself, for AMD
   counted from the slowest state on. HWP has its own, in each CPU. */
static enum { NOTHING, HWP, SPEEDSTEP, PSTATES } method;
static const char *const method_names[] = { "none", "hwp", "speedstep", "pstates" };
static const char *why_not = "it was not looked for";
static int lowest, highest, fastest_pstate;
static bool preference, bias, can_measure;
static uint64_t rated_mhz, level_mhz[256];      /* what a level means; 0: not known */

static enum cpupower_mode mode = CPUPOWER_BALANCED;
static bool sleeping;
static struct mutex power_lock;                 /* the two above, and writing to the CPUs */
MUTEX_STATS(cpupower, &power_lock, "cpupower");
static struct thread *chooser;                  /* only for a method where we choose */
static int current_level[MAX_CPUS];             /* what was last written; 0: nothing yet */

/* ---- What this CPU can do ------------------------------------------------- */

/* Those of family 6 whose multiples are where the definitions above say, and
   that may not have HWP. Older Atoms want a voltage too. */
static bool speedstep_model(const struct cpupower_ids *ids) {
    static const uint8_t models[] = {
        0x2A, 0x2D, 0x3A, 0x3E,                         /* Sandy Bridge, Ivy Bridge */
        0x3C, 0x3F, 0x45, 0x46, 0x3D, 0x47, 0x4F, 0x56, /* Haswell, Broadwell */
        0x4E, 0x5E, 0x55, 0x8E, 0x9E,                   /* Skylake, Kaby Lake */
        0x5C, 0x5F, 0x7A,                               /* Goldmont */
    };
    for (size_t i = 0; i < sizeof(models); i++) if (ids->family == 6 && ids->model == models[i]) return true;
    return false;
}

static bool find_speedstep(const struct cpupower_ids *ids, uint64_t tsc_mhz) {
    uint64_t info, misc, turbo;
    if (!ids->speedstep || !speedstep_model(ids) || !msr_read_try(MSR_PLATFORM_INFO, &info)) return false;
    int rated = (info >> 8) & 0xFF;
    lowest = (info >> 40) & 0xFF;
    highest = rated;
    if (lowest == 0 || lowest > rated) return false;
    if ((ids->leaf6_eax & LEAF6_TURBO) && msr_read_try(MSR_MISC_ENABLE, &misc) && !(misc & MISC_NO_TURBO) &&
        msr_read_try(MSR_TURBO_LIMIT, &turbo) && (int)(turbo & 0xFF) > highest) highest = turbo & 0xFF;
    /* The TSC runs at the rated speed. */
    for (int i = lowest; i <= highest; i++) level_mhz[i] = tsc_mhz * (uint64_t)i / (uint64_t)rated;
    return true;
}

static uint64_t pstate_mhz(const struct cpupower_ids *ids, uint64_t definition) {
    if (ids->family >= 0x1A) return (definition & 0xFFF) * 5;
    uint64_t divisor = (definition >> 8) & 0x3F;
    return divisor ? (definition & 0xFF) * 200 / divisor : 0;
}

static bool find_pstates(const struct cpupower_ids *ids) {
    uint64_t limit, definition;
    if (!ids->hw_pstate || ids->family < 0x17 || !msr_read_try(MSR_PSTATE_LIMIT, &limit)) return false;
    int fastest = limit & 7, slowest = (limit >> 4) & 7;
    if (fastest > slowest) return false;
    for (int p = fastest; p <= slowest; p++) {
        if (!msr_read_try(MSR_PSTATE_0 + (uint32_t)p, &definition) || !(definition >> 63)) return false;
        level_mhz[1 + slowest - p] = pstate_mhz(ids, definition);
    }
    lowest = 1;
    highest = 1 + slowest - fastest;
    fastest_pstate = fastest;
    return true;
}

const char *cpupower_find(const struct cpupower_ids *ids, uint64_t tsc_mhz) {
    method = NOTHING;
    lowest = highest = 0;
    rated_mhz = tsc_mhz;
    memset(level_mhz, 0, sizeof(level_mhz));
    memset(current_level, 0, sizeof(current_level));
    can_measure = !ids->virtual_machine && (ids->leaf6_ecx & LEAF6C_APERF);
    preference = ids->leaf6_eax & LEAF6_HWP_PREFERENCE;
    bias = ids->leaf6_ecx & LEAF6C_ENERGY_BIAS;
    if (ids->virtual_machine) return why_not = "this is a virtual machine: the host decides";
    if (ids->intel && (ids->leaf6_eax & LEAF6_HWP)) method = HWP;
    else if (ids->intel && find_speedstep(ids, tsc_mhz)) method = SPEEDSTEP;
    else if (ids->amd && find_pstates(ids)) method = PSTATES;
    return why_not = method == NOTHING ? "inos has no way to set it on this CPU" : NULL;
}

/* ---- Setting it ------------------------------------------------------------ */

int cpupower_level(int low, int high, uint64_t busy) {
    return busy >= 80 ? high : low + (high - low) * (int)busy / 80;
}

static bool write_hwp(enum cpupower_mode to, bool asleep) {
    static const uint8_t preferences[] = { 0, 0x80, 0xFF }, biases[] = { 0, 6, 15 };
    uint64_t can;
    if (!msr_write_try(MSR_PM_ENABLE, 1) || !msr_read_try(MSR_HWP_CAPABILITIES, &can)) return false;
    uint64_t high = can & 0xFF, low = (can >> 24) & 0xFF;
    if (high == 0 || low > high) return false;
    if (asleep) {
        high = low;
        to = CPUPOWER_SAVE;
    } else if (to == CPUPOWER_PERFORMANCE) {
        low = high;
    }
    uint64_t request = low | high << 8;
    if (preference) request |= (uint64_t)preferences[to] << HWP_PREFERENCE_SHIFT;
    else if (bias) msr_write_try(MSR_ENERGY_BIAS, biases[to]);
    return msr_write_try(MSR_HWP_REQUEST, request);
}

bool cpupower_write(int cpu, enum cpupower_mode to, bool asleep, uint64_t busy) {
    if (method == NOTHING) return false;
    if (method == HWP) return write_hwp(to, asleep);
    int level = asleep || to == CPUPOWER_SAVE ? lowest
              : to == CPUPOWER_PERFORMANCE    ? highest
                                              : cpupower_level(lowest, highest, busy);
    if (level == current_level[cpu]) return true;
    bool ok = method == SPEEDSTEP ? msr_write_try(MSR_PERF_CTL, (uint64_t)level << 8)
                                  : msr_write_try(MSR_PSTATE_CONTROL, (uint64_t)(fastest_pstate + highest - level));
    if (ok) current_level[cpu] = level;
    return ok;
}

struct order {
    uint64_t busy;
    bool ok;
};

/* On the CPU itself, in an interrupt. */
static void write_here(void *arg) {
    struct order *o = arg;
    o->ok = cpupower_write(cpu_current()->index, mode, sleeping, o->busy);
}

/* With power_lock held. */
static bool write_all(void) {
    bool ok = true;
    for (int c = 0; c < cpu_count; c++) {
        struct order o = { .busy = 100 };       /* fast, until the next look */
        if (!cpus[c].online) continue;
        smp_call(c, write_here, &o);
        ok = ok && o.ok;
    }
    return ok;
}

static void choose(void *arg) {
    (void)arg;
    static uint64_t last[MAX_CPUS], last_idle[MAX_CPUS];
    for (;;) {
        mutex_lock(&power_lock);
        bool ours = mode == CPUPOWER_BALANCED && !sleeping;
        for (int c = 0; c < cpu_count; c++) {
            uint64_t now = tsc_now(), idle = cpus[c].online ? cpu_idle_tsc(c) : 0;
            uint64_t time = now - last[c], unused = idle - last_idle[c];
            struct order o = { .busy = time && unused < time ? 100 - unused * 100 / time : 0 };
            last[c] = now;
            last_idle[c] = idle;
            if (!ours || !cpus[c].online || cpupower_level(lowest, highest, o.busy) == current_level[c]) continue;
            smp_call(c, write_here, &o);
        }
        mutex_unlock(&power_lock);
        /* Nothing to choose: until somebody changes that. */
        if (ours) thread_sleep(LOOK_MS);
        else thread_block();
    }
}

bool cpupower_set_mode(enum cpupower_mode to) {
    if (method == NOTHING) return false;
    mutex_lock(&power_lock);
    mode = to;
    bool ok = write_all();
    mutex_unlock(&power_lock);
    if (chooser) thread_unblock(chooser);
    return ok;
}

void cpupower_sleep(bool asleep) {
    if (method == NOTHING) return;
    mutex_lock(&power_lock);
    sleeping = asleep;
    write_all();
    mutex_unlock(&power_lock);
    if (chooser) thread_unblock(chooser);
}

/* ---- The deepest idle state -------------------------------------------------- */

uint32_t cpupower_idle_hint(uint32_t edx) {
    /* Four bits for each of C0 to C7: how many kinds of it there are. The hint
       has the state, less one, in bits 4-7 and the kind in bits 0-3. */
    for (uint32_t c = 7; c >= 1; c--) {
        uint32_t kinds = (edx >> (4 * c)) & 0xF;
        if (kinds) return (c - 1) << 4 | (kinds - 1);
    }
    return 0;
}

uint32_t cpupower_deepest_idle(void) {
    if (!cpu_has.monitor || !cpu_has.invariant_tsc || cpuid(0, 0).eax < 6) return 0;
    if (!(cpuid(6, 0).eax & LEAF6_TIMER_RUNS_ON)) return 0;
    return cpupower_idle_hint(cpuid(5, 0).edx);
}

/* ---- Starting, and what there is ------------------------------------------- */

static void read_ids(struct cpupower_ids *ids) {
    struct cpuid_result vendor = cpuid(0, 0), one = cpuid(1, 0);
    memset(ids, 0, sizeof(*ids));
    ids->intel = vendor.ebx == 0x756E6547;              /* "Genu", "Auth" */
    ids->amd = vendor.ebx == 0x68747541;
    ids->family = (one.eax >> 8) & 0xF;
    ids->model = (one.eax >> 4) & 0xF;
    if (ids->family == 6 || ids->family == 15) ids->model |= (one.eax >> 12) & 0xF0;
    if (ids->family == 15) ids->family += (one.eax >> 20) & 0xFF;
    ids->speedstep = one.ecx & (1u << 7);
    ids->virtual_machine = one.ecx & (1u << 31);
    if (vendor.eax >= 6) {
        struct cpuid_result power = cpuid(6, 0);
        ids->leaf6_eax = power.eax;
        ids->leaf6_ecx = power.ecx;
    }
    if (cpuid(0x80000000, 0).eax >= 0x80000007) ids->hw_pstate = cpuid(0x80000007, 0).edx & (1u << 7);
}

void cpupower_init(void) {
    struct cpupower_ids ids;
    read_ids(&ids);
    if (cmdline_has("nocpupower")) {
        why_not = "the kernel's command line says nocpupower";
    } else if (cpupower_find(&ids, tsc_per_ms / 1000) == NULL && !cpupower_set_mode(CPUPOWER_BALANCED)) {
        method = NOTHING;
        why_not = "a CPU refused";
    }
    if (method == NOTHING) {
        kprintf("CPU speed: left alone: %s\n", why_not);
        return;
    }
    if (method != HWP) {
        chooser = thread_create_paused("cpupower", choose, NULL);
        if (chooser) thread_resume(chooser);
        else cpupower_set_mode(CPUPOWER_PERFORMANCE);   /* nobody would make it faster again */
    }
    kprintf("CPU speed: %s, %s\n", method_names[method], cpupower_mode_name(mode));
}

const char *cpupower_mode_name(enum cpupower_mode m) {
    static const char *const names[CPUPOWER_MODES] = { "performance", "balanced", "powersave" };
    return names[m];
}

struct speed {
    uint64_t real, rated;
    bool ok;
};

static void read_speed(void *arg) {
    struct speed *s = arg;
    s->ok = msr_read_try(MSR_MPERF, &s->rated) && msr_read_try(MSR_APERF, &s->real);
}

/* How fast CPU c really was, on average while it ran, since the last time
   somebody asked. 0 if it cannot be said. */
static uint64_t measured_mhz(int c) {
    static struct speed last[MAX_CPUS];
    static uint64_t mhz[MAX_CPUS];
    struct speed now = { 0 };
    if (!can_measure) return 0;
    smp_call(c, read_speed, &now);
    uint64_t rated = now.rated - last[c].rated;
    if (!now.ok) return 0;
    if (rated > 100000) {                               /* else too short to say: as before */
        mhz[c] = rated_mhz * ((now.real - last[c].real) / 1000) / (rated / 1000);
        last[c] = now;
    }
    return mhz[c];
}

void cpupower_show(void) {
    kprintf("method %s\n", method_names[method]);
    if (method == NOTHING) {
        kprintf("reason %s\n", why_not);
        return;
    }
    mutex_lock(&power_lock);
    kprintf("mode %s\n", cpupower_mode_name(mode));
    if (method != HWP) kprintf("lowest-mhz %lu\nhighest-mhz %lu\n", level_mhz[lowest], level_mhz[highest]);
    for (int c = 0; c < cpu_count; c++) {
        if (!cpus[c].online) continue;
        uint64_t mhz = measured_mhz(c);
        if (mhz) kprintf("cpu%d-mhz %lu\n", c, mhz);
        else if (method != HWP) kprintf("cpu%d-mhz %lu\n", c, level_mhz[current_level[c]]);
    }
    mutex_unlock(&power_lock);
}

bool cpupower_test_registers(void) {
    uint64_t value = 0;
    bool there = msr_read_try(0x12345678, &value);
    bool taken = msr_write_try(0x12345678, value);
    kprintf("A register that no CPU has: reading it %s, writing it %s.\n", there ? "gives 0 here" : "was refused",
            taken ? "does nothing here" : "was refused");
    return value == 0;
}
