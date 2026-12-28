#include "cpu_features.h"
#include "print.h"
#include "string.h"

struct cpu_features cpu_has, cpu_on;

/* No canaries in what runs before there is one, or before GS is set up. */
#define EARLY __attribute__((no_stack_protector))

/* A leaf the CPU does not have would give another one's bits. */
EARLY static struct cpuid_result leaf_or_zero(uint32_t leaf) {
    struct cpuid_result none = { 0, 0, 0, 0 };
    return cpuid(leaf & 0x80000000, 0).eax >= leaf ? cpuid(leaf, 0) : none;
}

EARLY static void detect(struct cpu_features *f) {
#define EAX eax
#define EBX ebx
#define ECX ecx
#define EDX edx
#define FIND(name, text, leaf, reg, bit) f->name = (leaf_or_zero(leaf).reg >> (bit)) & 1;
    CPU_FEATURES(FIND)
#undef FIND
}

EARLY void cpu_features_init(void) {
    detect(&cpu_has);
}

EARLY bool cpu_features_match(const char **missing) {
    struct cpu_features here;
    detect(&here);
#define CHECK(name, text, leaf, reg, bit)       \
    if (cpu_on.name && !here.name) {            \
        *missing = text;                        \
        return false;                           \
    }
    CPU_FEATURES(CHECK)
#undef CHECK
    return true;
}

/* The brand string: 48 characters in three leaves, often with spaces first. */
static void print_brand(void) {
    char text[49] = "";
    if (cpuid(0x80000000, 0).eax < 0x80000004) return;
    for (uint32_t i = 0; i < 3; i++) {
        struct cpuid_result r = cpuid(0x80000002 + i, 0);
        memcpy(text + 16 * i, &r, sizeof(r));
    }
    const char *start = text;
    while (*start == ' ') start++;
    kprintf("CPU model: %s\n", start);
}

void cpu_features_list(void) {
    print_brand();
#define SHOW(name, text, leaf, reg, bit) \
    kprintf("  %s: %s\n", text, cpu_on.name ? "on" : cpu_has.name ? "not used" : "not supported by this CPU");
    CPU_FEATURES(SHOW)
#undef SHOW
}
