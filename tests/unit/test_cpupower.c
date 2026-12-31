/* How the CPUs' speed is set (kernel/arch/x86_64/cpu/cpupower.c), on CPUs made of paper: a few
   registers each, and everything else faults. */
#include "unit.h"
#include "cpupower.h"
#include "msr.h"

static struct reg { uint32_t number; uint64_t value; int writes; } regs[16];
static int reg_count;

static void cpu_with(const struct reg *list, int count) {
    for (int i = 0; i < count; i++) regs[i] = list[i];
    reg_count = count;
}

static struct reg *find_reg(uint32_t number) {
    for (int i = 0; i < reg_count; i++) if (regs[i].number == number) return &regs[i];
    return NULL;
}

bool msr_read_try(uint32_t number, uint64_t *value) {
    struct reg *r = find_reg(number);
    if (r) *value = r->value;
    return r != NULL;
}

bool msr_write_try(uint32_t number, uint64_t value) {
    struct reg *r = find_reg(number);
    if (r == NULL) return false;
    r->value = value;
    r->writes++;
    return true;
}

static uint64_t in(uint32_t number) { return find_reg(number)->value; }

TEST(cpupower_level) {
    CHECK_INT(cpupower_level(8, 40, 0), 8);
    CHECK_INT(cpupower_level(8, 40, 40), 24);
    CHECK_INT(cpupower_level(8, 40, 79), 39);
    CHECK_INT(cpupower_level(8, 40, 80), 40);
    CHECK_INT(cpupower_level(8, 40, 100), 40);
    CHECK_INT(cpupower_level(1, 1, 50), 1);
}

TEST(cpupower_idle_hint) {
    CHECK_INT(cpupower_idle_hint(0), 0);
    CHECK_INT(cpupower_idle_hint(0x00000020), 0x01);    /* C1 and C1E */
    CHECK_INT(cpupower_idle_hint(0x00001120), 0x20);
    CHECK_INT(cpupower_idle_hint(0x11142120), 0x60);
    CHECK_INT(cpupower_idle_hint(0x00000005), 0);       /* C0 is not idle */
}

TEST(cpupower_hwp) {
    static const struct reg all[] = { { 0x770, 0, 0 }, { 0x771, 0x080A1C2A, 0 }, { 0x774, 0, 0 }, { 0x1B0, 7, 0 } };
    struct cpupower_ids ids = { .intel = true, .family = 6, .model = 0x9A, .leaf6_eax = 1u << 7 | 1u << 10,
                                .leaf6_ecx = 1u << 3 };
    cpu_with(all, 4);
    CHECK(cpupower_find(&ids, 2400) == NULL);
    CHECK(cpupower_write(0, CPUPOWER_BALANCED, false, 100));
    CHECK_INT(in(0x770), 1);
    CHECK_INT(in(0x774), 0x80002A08);
    CHECK(cpupower_write(0, CPUPOWER_PERFORMANCE, false, 0));
    CHECK_INT(in(0x774), 0x00002A2A);
    CHECK(cpupower_write(0, CPUPOWER_SAVE, false, 100));
    CHECK_INT(in(0x774), 0xFF002A08);
    CHECK(cpupower_write(0, CPUPOWER_PERFORMANCE, true, 100));      /* asleep: the lowest */
    CHECK_INT(in(0x774), 0xFF000808);
    CHECK_INT(in(0x1B0), 7);                            /* not used, as the request can say it */

    ids.leaf6_eax = 1u << 7;                            /* no preference in the request */
    CHECK(cpupower_find(&ids, 2400) == NULL);
    CHECK(cpupower_write(0, CPUPOWER_SAVE, false, 100));
    CHECK_INT(in(0x774), 0x00002A08);
    CHECK_INT(in(0x1B0), 15);

    find_reg(0x771)->value = 0;                         /* it says nothing of use: leave it */
    CHECK(!cpupower_write(0, CPUPOWER_BALANCED, false, 100));
}

TEST(cpupower_speedstep) {
    /* 800 MHz to 3.4 GHz, 3.9 with turbo. */
    static const struct reg all[] = { { 0xCE, 0x0000080000002200, 0 }, { 0x199, 0, 0 }, { 0x1A0, 0, 0 }, { 0x1AD, 0x25262727, 0 } };
    struct cpupower_ids ids = { .intel = true, .family = 6, .model = 0x3C, .leaf6_eax = 1u << 1, .speedstep = true };
    cpu_with(all, 4);
    CHECK(cpupower_find(&ids, 3400) == NULL);
    CHECK(cpupower_write(0, CPUPOWER_BALANCED, false, 100));
    CHECK_INT(in(0x199), 0x2700);
    CHECK(cpupower_write(0, CPUPOWER_BALANCED, false, 95));
    CHECK_INT(find_reg(0x199)->writes, 1);              /* the same again: nothing to do */
    CHECK(cpupower_write(0, CPUPOWER_BALANCED, false, 0));
    CHECK_INT(in(0x199), 0x0800);
    CHECK(cpupower_write(1, CPUPOWER_PERFORMANCE, false, 0));       /* each CPU for itself */
    CHECK_INT(in(0x199), 0x2700);
    CHECK(cpupower_write(1, CPUPOWER_PERFORMANCE, true, 100));
    CHECK_INT(in(0x199), 0x0800);

    find_reg(0x1A0)->value = 1ull << 38;                /* the firmware does not want turbo */
    CHECK(cpupower_find(&ids, 3400) == NULL);
    CHECK(cpupower_write(0, CPUPOWER_PERFORMANCE, false, 0));
    CHECK_INT(in(0x199), 0x2200);

    find_reg(0xCE)->value = 0;                          /* nonsense, or no register: leave it */
    CHECK(cpupower_find(&ids, 3400) != NULL);
    cpu_with(all + 1, 3);
    CHECK(cpupower_find(&ids, 3400) != NULL);
    cpu_with(all, 4);
    ids.model = 0x37;                                   /* Silvermont wants a voltage too */
    CHECK(cpupower_find(&ids, 3400) != NULL);
}

TEST(cpupower_pstates) {
    static const struct reg all[] = { { 0xC0010061, 0x20, 0 }, { 0xC0010062, 7, 0 }, { 0xC0010064, 1ull << 63 | 0x0890, 0 },
                                      { 0xC0010065, 1ull << 63 | 0x0A8C, 0 }, { 0xC0010066, 1ull << 63 | 0x0C84, 0 } };
    struct cpupower_ids ids = { .amd = true, .family = 0x19, .model = 0x21, .hw_pstate = true };
    cpu_with(all, 5);
    CHECK(cpupower_find(&ids, 3600) == NULL);
    CHECK(cpupower_write(0, CPUPOWER_BALANCED, false, 100));
    CHECK_INT(in(0xC0010062), 0);
    CHECK(cpupower_write(0, CPUPOWER_BALANCED, false, 45));
    CHECK_INT(in(0xC0010062), 1);
    CHECK(cpupower_write(0, CPUPOWER_SAVE, false, 100));
    CHECK_INT(in(0xC0010062), 2);

    find_reg(0xC0010061)->value = 0x21;                 /* the fastest is not allowed */
    CHECK(cpupower_find(&ids, 3600) == NULL);
    CHECK(cpupower_write(0, CPUPOWER_PERFORMANCE, false, 100));
    CHECK_INT(in(0xC0010062), 1);
    CHECK(cpupower_write(0, CPUPOWER_PERFORMANCE, true, 100));
    CHECK_INT(in(0xC0010062), 2);

    ids.family = 0x15;                                  /* these number them in another way */
    CHECK(cpupower_find(&ids, 3600) != NULL);
}

TEST(cpupower_leaves_alone) {
    struct cpupower_ids ids = { .intel = true, .family = 6, .model = 0x9A, .leaf6_eax = 1u << 7, .virtual_machine = true };
    cpu_with(NULL, 0);
    CHECK(cpupower_find(&ids, 2400) != NULL);
    CHECK(!cpupower_write(0, CPUPOWER_PERFORMANCE, false, 100));
    ids = (struct cpupower_ids){ .family = 6 };
    CHECK(cpupower_find(&ids, 2400) != NULL);
}
