/* FAT32's 8.3 and long names. The functions are static, so this file takes
   in the driver itself. What they do not call needs a disk, and is not used. */
#include "../../kernel/fs/fat/fat.c"
#include "unit.h"

static const char *short_name(const char *name) {
    static char out[13];
    struct dir_entry e;
    if (!make_short_name(name, strlen(name), &e)) return NULL;
    format_name(&e, out);
    return out;
}

TEST(short_names) {
    CHECK_TEXT(short_name("HELLO.TXT"), "HELLO.TXT");
    CHECK_TEXT(short_name("hello.txt"), "hello.txt");   /* the case flags */
    CHECK_TEXT(short_name("README"), "README");
    CHECK_TEXT(short_name("name.C"), "name.C");         /* one case in each part */
    CHECK_TEXT(short_name("A1~$_.B-2"), "A1~$_.B-2");
    CHECK_TEXT(short_name("12345678.123"), "12345678.123");
    CHECK(short_name("123456789") == NULL);             /* these need a long name */
    CHECK(short_name("a.html") == NULL);
    CHECK(short_name("Mixed.txt") == NULL);
    CHECK(short_name("two.dots.c") == NULL);
    CHECK(short_name(".profile") == NULL);
    CHECK(short_name("end.") == NULL);
    CHECK(short_name("a b") == NULL);
}

TEST(long_names) {
    CHECK(long_name_ok("A Long-File Name.html", 21));
    CHECK(!long_name_ok("a/b", 3));
    CHECK(!long_name_ok("what?", 5));
    CHECK(!long_name_ok("..", 2));
    CHECK(!long_name_ok(" . ", 3));
    CHECK(!long_name_ok("caf\xC3\xA9", 5));
    CHECK(!long_name_ok("", 0));
}

/* A long name cut into its pieces, last piece first, as on a disk. */
static int cut(const char *name, uint8_t checksum, struct lfn_entry *out) {
    int length = (int)strlen(name), pieces = (length + LFN_CHARS) / LFN_CHARS;
    if (length % LFN_CHARS == 0) pieces = length / LFN_CHARS;
    for (int p = 0; p < pieces; p++) {
        struct lfn_entry *l = &out[pieces - 1 - p];
        memset(l, 0xFF, sizeof(*l));
        l->order = (uint8_t)((p + 1) | (p == pieces - 1 ? LFN_LAST : 0));
        l->attributes = ATTR_LONG_NAME;
        l->checksum = checksum;
        for (int i = 0; i < LFN_CHARS && p * LFN_CHARS + i <= length; i++) {
            uint16_t c = (uint8_t)name[p * LFN_CHARS + i];
            int at = i < 5 ? 1 + 2 * i : i < 11 ? 14 + 2 * (i - 5) : 28 + 2 * (i - 11);
            memcpy((uint8_t *)l + at, &c, 2);
        }
    }
    return pieces;
}

TEST(long_name_pieces) {
    static const char *const names[] = {
        "a", "exactly13char", "fourteen chars", "A Long File Name That Takes Several Pieces.html",
    };
    struct lfn_entry pieces[8];
    for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
        struct lfn_state s = { .expect = 0 };
        int count = cut(names[n], 0x5A, pieces);
        for (int i = 0; i < count; i++) lfn_take(&s, &pieces[i], 100 + (uint32_t)i);
        CHECK_INT(s.expect, 0);
        CHECK(s.usable);
        CHECK_TEXT(s.name, names[n]);
        CHECK_INT(s.first, 100);
    }
}

TEST(long_name_pieces_damaged) {
    struct lfn_entry pieces[8];
    struct lfn_state s = { .expect = 0 };
    cut("A Long File Name That Takes Several Pieces.html", 1, pieces);
    lfn_take(&s, &pieces[0], 0);
    lfn_take(&s, &pieces[2], 0);                        /* one is missing */
    CHECK_INT(s.expect, 0);
    lfn_take(&s, &pieces[0], 0);
    pieces[1].checksum = 2;                             /* another name's */
    lfn_take(&s, &pieces[1], 0);
    CHECK_INT(s.expect, 0);
    /* Any 32 bytes at all must not write outside the name. */
    for (int round = 0; round < 20000; round++) {
        uint64_t *words = (uint64_t *)(void *)pieces;
        for (int i = 0; i < 4; i++) words[i] = unit_random();
        lfn_take(&s, &pieces[0], 0);
    }
}

TEST(short_checksums) {
    struct dir_entry e;
    CHECK(make_short_name("FOO.BAR", 7, &e));
    uint8_t sum = 0;                                    /* as the FAT specification has it */
    for (const char *p = "FOO     BAR"; *p; p++) sum = (uint8_t)((sum << 7 | sum >> 1) + *p);
    CHECK_INT(short_checksum(&e), sum);
}
