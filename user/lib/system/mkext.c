#include "mkext.h"
#include "libc.h"

/* The layout is docs/storage.md's and the Linux kernel's "ext4 Data Structures and
   Algorithms": groups of 32768 blocks, each with its bitmaps and inodes. */
#define BLOCK          4096
#define PER_GROUP      32768
#define INODE          256
#define INODES_IN_BLOCK (BLOCK / INODE)
#define BYTES_PER_INODE 16384
#define FIRST_FREE_INODE 11             /* the ones before it have a meaning */
#define ROOT_INODE     2
#define JOURNAL_INODE  8
#define JOURNAL_BLOCKS 1024             /* 4 MiB: the least that ext3 takes */
#define JOURNAL_FROM   (32ull << 20)    /* disks of this size and up get one */
#define LOST_BLOCKS    4                /* room in lost+found, which e2fsck wants made before it needs it */
#define DIRECT         12
#define GROUPS_MOST    8192             /* 1 TiB */
#define TOO_SMALL      "it is too small"

struct ext {
    uint64_t blocks;
    uint32_t groups, inodes_per_group, table_blocks, gdt_blocks;
    bool journal;
    bool (*write)(void *, uint64_t, uint32_t, const void *);
    void *context;
    bool failed;
};

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void big32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }

static void write_block(struct ext *e, uint64_t block, const uint8_t *data) {
    if (!e->failed && !e->write(e->context, block * (BLOCK / 512), BLOCK / 512, data)) e->failed = true;
}

/* Which groups have a copy of the superblock: 0, 1, and powers of 3, 5 and 7. */
static bool has_super(uint32_t group) {
    if (group <= 1) return true;
    for (uint32_t base = 3; base <= 7; base += 2) {
        uint64_t n = base;
        while (n < group) n *= base;
        if (n == group) return true;
    }
    return false;
}

static uint32_t blocks_in(const struct ext *e, uint32_t group) {
    uint64_t left = e->blocks - (uint64_t)group * PER_GROUP;
    return left < PER_GROUP ? (uint32_t)left : PER_GROUP;
}

/* Where a group's bitmaps are; its inodes come after them, then its files. */
static uint32_t before_bitmaps(const struct ext *e, uint32_t group) { return has_super(group) ? 1 + e->gdt_blocks : 0; }
static uint32_t overhead(const struct ext *e, uint32_t group) { return before_bitmaps(e, group) + 2 + e->table_blocks; }

/* What group 0 has more: the root, lost+found and the journal. */
static uint32_t first_files(const struct ext *e) { return 1 + LOST_BLOCKS + (e->journal ? 1 + JOURNAL_BLOCKS : 0); }

static void set_bits(uint8_t *map, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to; i++) map[i / 8] |= (uint8_t)(1 << i % 8);
}

static void put_inode(uint8_t *table, uint32_t number, uint32_t mode, uint32_t size, uint32_t links, uint32_t sectors, uint32_t now) {
    uint8_t *in = table + (number - 1) % INODES_IN_BLOCK * INODE;
    put16(in, mode);
    put32(in + 4, size);
    for (int i = 0; i < 3; i++) put32(in + 8 + 4 * i, now);
    put16(in + 26, links);
    put32(in + 28, sectors);
    put16(in + 128, 28);                /* how much of the second half is in use */
}

static uint8_t *inode_block(uint8_t *table, uint32_t number, int index) {
    return table + (number - 1) % INODES_IN_BLOCK * INODE + 40 + 4 * index;
}

static uint32_t put_entry(uint8_t *block, uint32_t at, uint32_t inode, const char *name, uint32_t length) {
    put32(block + at, inode);
    put16(block + at + 4, length);
    block[at + 6] = (uint8_t)strlen(name);
    block[at + 7] = 2;                  /* a directory */
    memcpy(block + at + 8, name, strlen(name));
    return at + length;
}

static void make_super(const struct ext *e, uint8_t *s, const char *label, uint32_t now, const uint8_t *random, uint32_t free_blocks) {
    memset(s, 0, 1024);
    put32(s, e->inodes_per_group * e->groups);
    put32(s + 4, (uint32_t)e->blocks);
    put32(s + 8, (uint32_t)(e->blocks / 20));                       /* for root alone */
    put32(s + 12, free_blocks);
    put32(s + 16, e->inodes_per_group * e->groups - FIRST_FREE_INODE);
    put32(s + 24, 2);                                               /* blocks of 1024 << 2 */
    put32(s + 28, 2);
    put32(s + 32, PER_GROUP);
    put32(s + 36, PER_GROUP);
    put32(s + 40, e->inodes_per_group);
    put32(s + 48, now);
    put16(s + 54, 0xFFFF);                                          /* no check after so many mounts */
    put16(s + 56, 0xEF53);
    put16(s + 58, 1);                                               /* clean */
    put16(s + 60, 1);                                               /* on errors: go on */
    put32(s + 64, now);
    put32(s + 76, 1);                                               /* revision 1: the fields from here on */
    put32(s + 84, FIRST_FREE_INODE);
    put16(s + 88, INODE);
    put32(s + 92, e->journal ? 4 : 0);
    put32(s + 96, 2);                                               /* directories say what an entry is */
    put32(s + 100, 1 | 2);                                          /* few superblocks; files over 2 GiB */
    memcpy(s + 104, random, 16);
    s[104 + 6] = (uint8_t)((s[104 + 6] & 0x0F) | 0x40);             /* a random UUID */
    s[104 + 8] = (uint8_t)((s[104 + 8] & 0x3F) | 0x80);
    memcpy(s + 120, label, strlen(label) < MKEXT_LABEL_MOST ? strlen(label) : MKEXT_LABEL_MOST);
    if (e->journal) put32(s + 224, JOURNAL_INODE);
    memcpy(s + 236, random + 16, 16);                               /* what hashes of names begin with */
    s[252] = 1;
    put32(s + 264, now);
    put16(s + 348, 28);
    put16(s + 350, 28);
}

const char *mkext(uint64_t sectors, bool (*write)(void *, uint64_t, uint32_t, const void *), void *context, const char *label,
                  uint32_t now, const uint8_t random[32]) {
    struct ext e = { .blocks = sectors / (BLOCK / 512), .write = write, .context = context };
    e.journal = sectors * 512 >= JOURNAL_FROM;
    if (e.blocks < 64) return TOO_SMALL;
    if (e.blocks > (uint64_t)GROUPS_MOST * PER_GROUP) return "it is too big: 1 TiB is the most";
    for (;;) {
        e.groups = (uint32_t)((e.blocks + PER_GROUP - 1) / PER_GROUP);
        uint64_t inodes = e.blocks * BLOCK / BYTES_PER_INODE / e.groups;
        if (inodes < 32) inodes = 32;
        e.table_blocks = (uint32_t)((inodes + INODES_IN_BLOCK - 1) / INODES_IN_BLOCK);
        e.inodes_per_group = e.table_blocks * INODES_IN_BLOCK;
        e.gdt_blocks = (e.groups * 32 + BLOCK - 1) / BLOCK;
        /* A last group with hardly any room for files is left out. */
        uint32_t last = e.groups - 1;
        if (last == 0 || blocks_in(&e, last) >= overhead(&e, last) + 50) break;
        e.blocks = (uint64_t)last * PER_GROUP;
    }
    if (overhead(&e, 0) + first_files(&e) + 8 > blocks_in(&e, 0)) return TOO_SMALL;

    uint8_t *block = malloc(BLOCK), *gdt = calloc(e.gdt_blocks, BLOCK), *super = malloc(1024);
    if (block == NULL || gdt == NULL || super == NULL) {
        free(block);
        free(gdt);
        free(super);
        return "there is not enough memory";
    }
    uint32_t free_blocks = 0;
    for (uint32_t g = 0; g < e.groups; g++) {
        uint8_t *d = gdt + g * 32;
        uint32_t at = g * PER_GROUP + before_bitmaps(&e, g), used = overhead(&e, g) + (g == 0 ? first_files(&e) : 0);
        put32(d, at);
        put32(d + 4, at + 1);
        put32(d + 8, at + 2);
        put16(d + 12, blocks_in(&e, g) - used);
        put16(d + 14, e.inodes_per_group - (g == 0 ? FIRST_FREE_INODE : 0));
        put16(d + 16, g == 0 ? 2 : 0);                              /* directories */
        free_blocks += blocks_in(&e, g) - used;
    }
    make_super(&e, super, label, now, random, free_blocks);

    /* No superblock on the disk until all else is there. */
    memset(block, 0, BLOCK);
    write_block(&e, 0, block);
    uint32_t files = overhead(&e, 0), root = files, lost = root + 1, map = lost + LOST_BLOCKS, journal = map + 1;
    for (uint32_t g = 0; g < e.groups && !e.failed; g++) {
        uint64_t at = (uint64_t)g * PER_GROUP;
        uint32_t used = overhead(&e, g) + (g == 0 ? first_files(&e) : 0);
        if (has_super(g)) {
            if (g > 0) {
                memset(block, 0, BLOCK);
                memcpy(block, super, 1024);
                put16(block + 90, g);
                write_block(&e, at, block);
            }
            for (uint32_t i = 0; i < e.gdt_blocks; i++) write_block(&e, at + 1 + i, gdt + (size_t)i * BLOCK);
        }
        at += before_bitmaps(&e, g);
        memset(block, 0, BLOCK);
        set_bits(block, 0, used);
        set_bits(block, blocks_in(&e, g), PER_GROUP);               /* what is not there is not free */
        write_block(&e, at, block);
        memset(block, 0, BLOCK);
        if (g == 0) set_bits(block, 0, FIRST_FREE_INODE);
        set_bits(block, e.inodes_per_group, PER_GROUP);
        write_block(&e, at + 1, block);
        for (uint32_t i = 0; i < e.table_blocks; i++) {
            memset(block, 0, BLOCK);
            if (g == 0 && i == 0) {
                put_inode(block, ROOT_INODE, 0x4000 | 01777, BLOCK, 3, 8, now);
                put32(inode_block(block, ROOT_INODE, 0), root);
                put_inode(block, FIRST_FREE_INODE, 0x4000 | 0700, LOST_BLOCKS * BLOCK, 2, LOST_BLOCKS * 8, now);
                for (int k = 0; k < LOST_BLOCKS; k++) put32(inode_block(block, FIRST_FREE_INODE, k), lost + (uint32_t)k);
                if (e.journal) {
                    put_inode(block, JOURNAL_INODE, 0x8000 | 0600, JOURNAL_BLOCKS * BLOCK, 1, (JOURNAL_BLOCKS + 1) * 8, now);
                    for (int k = 0; k < DIRECT; k++) put32(inode_block(block, JOURNAL_INODE, k), journal + (uint32_t)k);
                    put32(inode_block(block, JOURNAL_INODE, DIRECT), map);
                }
            }
            write_block(&e, at + 2 + i, block);
        }
    }

    memset(block, 0, BLOCK);
    uint32_t end = put_entry(block, 0, ROOT_INODE, ".", 12);
    end = put_entry(block, end, ROOT_INODE, "..", 12);
    put_entry(block, end, FIRST_FREE_INODE, "lost+found", BLOCK - end);
    write_block(&e, root, block);
    memset(block, 0, BLOCK);
    end = put_entry(block, 0, FIRST_FREE_INODE, ".", 12);
    put_entry(block, end, ROOT_INODE, "..", BLOCK - end);
    write_block(&e, lost, block);
    memset(block, 0, BLOCK);
    put16(block + 4, BLOCK);                                        /* an entry of nothing */
    for (uint32_t i = 1; i < LOST_BLOCKS; i++) write_block(&e, lost + i, block);
    if (e.journal) {
        memset(block, 0, BLOCK);
        for (uint32_t i = DIRECT; i < JOURNAL_BLOCKS; i++) put32(block + 4 * (i - DIRECT), journal + i);
        write_block(&e, map, block);
        memset(block, 0, BLOCK);
        for (uint32_t i = 1; i < JOURNAL_BLOCKS; i++) write_block(&e, journal + i, block);
        big32(block, 0xC03B3998);                                   /* its superblock, version 2 */
        big32(block + 4, 4);
        big32(block + 12, BLOCK);
        big32(block + 16, JOURNAL_BLOCKS);
        big32(block + 20, 1);                                       /* the first block of the log */
        big32(block + 24, 1);                                       /* and the first transaction's number */
        memcpy(block + 48, super + 104, 16);
        big32(block + 64, 1);
        write_block(&e, journal, block);
    }
    memset(block, 0, BLOCK);
    memcpy(block + 1024, super, 1024);
    write_block(&e, 0, block);
    free(block);
    free(gdt);
    free(super);
    return e.failed ? "it cannot be written" : NULL;
}
