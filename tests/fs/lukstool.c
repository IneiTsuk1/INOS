/* What /bin/cryptdisk and /bin/mkfs know of disks, run on an image on this computer,
   for tests/fstest.py. */
#include "libc.h"
#include "mkext.h"
#include "../../user/commands/cryptdisk/luks.h"
#include "../../kernel/security/crypto/aes.h"
#include "fstool.h"

static uint8_t *image;
static uint64_t sectors;

/* The other functions of the C library are this computer's own. */
ssize_t getrandom(void *out, size_t length, unsigned flags) {
    static uint64_t state = 0x9E3779B97F4A7C15ull;
    (void)flags;
    for (size_t i = 0; i < length; i++) {
        state = state * 6364136223846793005ull + host_now();
        ((uint8_t *)out)[i] = (uint8_t)(state >> 56);
    }
    return (ssize_t)length;
}

static bool transfer(void *context, bool write, uint64_t at, uint32_t count, void *data) {
    (void)context;
    if (at > sectors || count > sectors - at) return false;
    if (write) memcpy(image + at * 512, data, (size_t)count * 512);
    else memcpy(data, image + at * 512, (size_t)count * 512);
    return true;
}

/* The encrypted part, as kernel/block/crypt.c would write it. */
static struct luks_opened opened;
static struct aes_xts keys;
static bool write_inside(void *context, uint64_t at, uint32_t count, const void *data) {
    (void)context;
    if (at > opened.sectors || count > opened.sectors - at) return false;
    uint8_t *to = image + (opened.start + at) * 512;
    memcpy(to, data, (size_t)count * 512);
    for (uint32_t i = 0; i < count; i++) aes_xts_sector(&keys, true, opened.first + at + i, to + i * 512, 512);
    return true;
}
static bool write_plain(void *context, uint64_t at, uint32_t count, const void *data) {
    return transfer(context, true, at, count, (void *)data);
}

static const char *make_files(bool (*write)(void *, uint64_t, uint32_t, const void *), uint64_t count, const char *label) {
    uint8_t random[32];
    getrandom(random, sizeof(random), 0);
    return mkext(count, write, NULL, label, host_now(), random);
}

int fstool_main(int argc, char **argv, uint8_t *bytes, uint64_t size) {
    image = bytes;
    sectors = size / 512;
    struct luks_disk disk = { .sectors = sectors, .transfer = transfer };
    const char *what = argv[0], *wrong = "what?";
    if (strcmp(what, "mkfs") == 0 && argc == 2) {
        wrong = make_files(write_plain, sectors, argv[1]);
        if (!wrong) host_save(image);
    } else if (strcmp(what, "format") == 0 && argc == 3) {
        wrong = luks_format(&disk, argv[1], (uint32_t)atoi(argv[2]), &opened);
        if (!wrong) {
            aes_xts_set_key(&keys, opened.key, opened.key_bytes);
            wrong = make_files(write_inside, opened.sectors, "inos-data");
        }
        if (!wrong) host_save(image);
    } else if (strcmp(what, "open") == 0 && argc == 2) {
        wrong = luks_open(&disk, argv[1], &opened);
        if (!wrong) {
            printf("%lu %lu %lu %u ", (unsigned long)opened.start, (unsigned long)opened.sectors, (unsigned long)opened.first, opened.sector_size);
            for (size_t i = 0; i < opened.key_bytes; i++) printf("%02x", opened.key[i]);
            printf("\n");
        }
    } else if (strcmp(what, "decrypt") == 0 && argc == 2) {         /* the image becomes what is inside */
        wrong = luks_open(&disk, argv[1], &opened);
        if (!wrong) {
            aes_xts_set_key(&keys, opened.key, opened.key_bytes);
            uint32_t unit = opened.sector_size / 512;
            memmove(image, image + opened.start * 512, opened.sectors * 512);
            for (uint64_t i = 0; i < opened.sectors; i += unit) aes_xts_sector(&keys, false, opened.first + i, image + i * 512, opened.sector_size);
            host_save(image);
        }
    } else if (strcmp(what, "damage") == 0 && argc == 3) {          /* no crash, whatever the header says */
        uint64_t state = strtoull(argv[1], NULL, 10) * 1000003 + 1;
        for (int round = atoi(argv[2]); round > 0; round--) {
            uint64_t at[4];
            uint8_t was[4];
            for (int i = 0; i < 4; i++) {
                state = state * 6364136223846793005ull + 1442695040888963407ull;
                /* The binary header, or its JSON text. */
                at[i] = state >> 60 & 1 ? (state >> 32) % 592 : 4096 + (state >> 32) % 900;
                was[i] = image[at[i]];
                image[at[i]] = (uint8_t)(state >> 40);
            }
            luks_open(&disk, "wrong", &opened);
            for (int i = 3; i >= 0; i--) image[at[i]] = was[i];
        }
        wrong = NULL;
    }
    if (wrong) printf("%s\n", wrong);
    return wrong ? 1 : 0;
}
