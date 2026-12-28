/* Structures that grow with the ABI (usercopy.c, docs/abi.md). A program's
   memory is ours here, but for one address range that is not mapped. */
#include "cpu_features.h"
#include "unit.h"
#include "inos/errno.h"
#include "mmap.h"
#include "string.h"
#include "usercopy.h"
#include "vmm.h"

struct cpu_features cpu_has;
static bool unmapped;
bool vm_enter(struct thread *t) { (void)t; return false; }
void vm_leave(struct thread *t, bool locked) { (void)t, (void)locked; }
bool vmm_is_user_page(uint64_t address, bool write) { (void)address, (void)write; return !unmapped; }
bool vm_populate(uint64_t address, bool write) { (void)address, (void)write; return false; }

struct first { uint32_t size, a; };                     /* as it was published */
struct now   { uint32_t size, a, b, c; };               /* what the kernel knows */
struct later { uint32_t size, a, b, c, d[40]; };        /* what a newer program has */
#define TAKE(to, from) copy_struct_from_user(&(to), sizeof(to), sizeof(struct first), (uint64_t)&(from))
#define GIVE(to, from) copy_struct_to_user((uint64_t)&(to), &(from), sizeof(from), sizeof(struct first))

TEST(struct_from_an_older_program) {
    struct first old = { sizeof(old), 5 };
    struct now k = { 9, 9, 9, 9 };
    CHECK_INT(TAKE(k, old), 0);
    CHECK_INT(k.size, sizeof(old));
    CHECK_INT(k.a, 5);
    CHECK_INT(k.b, 0);
    CHECK_INT(k.c, 0);
}

TEST(struct_from_a_newer_program) {
    struct later new = { sizeof(new), 1, 2, 3, { 0 } };
    struct now k;
    CHECK_INT(TAKE(k, new), 0);                         /* it asks for nothing new */
    CHECK_INT(k.c, 3);
    new.d[39] = 1;                                      /* the last word counts too */
    CHECK_INT(TAKE(k, new), -E2BIG);
    new.d[39] = 0;
    new.d[0] = 0x01000000;
    CHECK_INT(TAKE(k, new), -E2BIG);
}

TEST(struct_with_a_bad_size) {
    struct now k, p = { 0, 1, 2, 3 };
    CHECK_INT(TAKE(k, p), -EINVAL);
    p.size = sizeof(struct first) - 1;
    CHECK_INT(TAKE(k, p), -EINVAL);
    p.size = 0xFFFFFFFF;
    CHECK_INT(TAKE(k, p), -E2BIG);
    p.size = sizeof(p);
    unmapped = true;
    CHECK_INT(TAKE(k, p), -EFAULT);
    CHECK_INT(GIVE(p, k), -EFAULT);
    unmapped = false;
    CHECK_INT(copy_struct_from_user(&k, sizeof(k), sizeof(struct first), 0xFFFF800000000000ull), -EFAULT);
}

TEST(struct_to_a_program) {
    struct now k = { 0, 1, 2, 3 };
    struct { struct first s; uint32_t after; } old = { { sizeof(struct first), 0 }, 77 };
    CHECK_INT(GIVE(old.s, k), 0);
    CHECK_INT(old.s.a, 1);
    CHECK_INT(old.after, 77);                           /* not a byte more than it has room for */
    struct later new;
    memset(&new, 0, sizeof(new));
    new.size = sizeof(new);
    CHECK_INT(GIVE(new, k), 0);
    CHECK_INT(new.size, sizeof(k));                     /* so much of it is filled in */
    CHECK_INT(new.c, 3);
    new.size = 4;
    CHECK_INT(GIVE(new, k), -EINVAL);
}
