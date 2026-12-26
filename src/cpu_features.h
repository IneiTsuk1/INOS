#pragma once
#include <stdbool.h>
#include <stdint.h>

/* What the CPU can do (cpu_has), and which of it inos has switched on or
   uses (cpu_on). All of it is found in one place, at the start of the boot;
   the code that switches a feature on asks cpu_has first and then says so in
   cpu_on. Whoever needs a feature asks cpu_on: it may be there but switched
   off (protect off), not work (the TSC deadline of some machines), or be one
   that inos has no code for.

   To add one, add a line: its name in the structs, its name for people, and
   the CPUID leaf (subleaf 0), register and bit that tell. */
#define CPU_FEATURES(X)                                                      \
    X(sse,           "SSE",           1,          EDX, 25)                   \
    X(sse2,          "SSE2",          1,          EDX, 26)                   \
    X(xsave,         "XSAVE",         1,          ECX, 26)                   \
    X(avx,           "AVX",           1,          ECX, 28)                   \
    X(avx2,          "AVX2",          7,          EBX, 5)                    \
    X(avx512f,       "AVX-512",       7,          EBX, 16)                   \
    X(syscall,       "SYSCALL",       0x80000001, EDX, 11)                   \
    X(nx,            "NX",            0x80000001, EDX, 20)                   \
    X(smep,          "SMEP",          7,          EBX, 7)                    \
    X(smap,          "SMAP",          7,          EBX, 20)                   \
    X(umip,          "UMIP",          7,          ECX, 2)                    \
    X(pge,           "PGE",           1,          EDX, 13)                   \
    X(pat,           "PAT",           1,          EDX, 16)                   \
    X(pcid,          "PCID",          1,          ECX, 17)                   \
    X(invpcid,       "INVPCID",       7,          EBX, 10)                   \
    X(huge_1g,       "1 GiB pages",   0x80000001, EDX, 26)                   \
    X(fsgsbase,      "FSGSBASE",      7,          EBX, 0)                    \
    X(rdrand,        "RDRAND",        1,          ECX, 30)                   \
    X(rdseed,        "RDSEED",        7,          EBX, 18)                   \
    X(invariant_tsc, "invariant TSC", 0x80000007, EDX, 8)                    \
    X(tsc_deadline,  "TSC deadline",  1,          ECX, 24)                   \
    X(x2apic,        "x2APIC",        1,          ECX, 21)                   \
    X(monitor,       "MONITOR/MWAIT", 1,          ECX, 3)                    \
    X(mce,           "machine check exceptions", 1, EDX, 7)                  \
    X(mca,           "machine check banks",      1, EDX, 14)

struct cpu_features {
#define FIELD(name, text, leaf, reg, bit) bool name;
    CPU_FEATURES(FIELD)
#undef FIELD
};

extern struct cpu_features cpu_has, cpu_on;

struct cpuid_result {
    uint32_t eax, ebx, ecx, edx;
};

static inline struct cpuid_result cpuid(uint32_t leaf, uint32_t subleaf) {
    struct cpuid_result r;
    __asm__ volatile ("cpuid" : "=a"(r.eax), "=b"(r.ebx), "=c"(r.ecx), "=d"(r.edx)
                      : "a"(leaf), "c"(subleaf));
    return r;
}

/* Fill in cpu_has, on the first CPU: the first thing kmain does. */
void cpu_features_init(void);

/* On another CPU, before it switches anything on: does it have everything
   that is in cpu_on? If not, *missing says what it lacks. */
bool cpu_features_match(const char **missing);

/* Print the CPU's name and every feature: on, not used, or not there. */
void cpu_features_list(void);
