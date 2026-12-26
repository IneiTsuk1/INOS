/* uuid: /dev/uuid, where every read from the start gives a new random UUID
   (version 4, RFC 9562) as a line of text. A small module that does something
   useful, and an example of how to write one (docs/modules.md). */
#include "module.h"
#include "devfs.h"
#include "random.h"
#include "string.h"

#define UUID_LINE 37                    /* 36 characters and '\n' */

static uint64_t uuid_size(void) {
    return UUID_LINE;
}

static int64_t uuid_read(uint64_t offset, void *buffer, uint64_t length) {
    static const char digits[] = "0123456789abcdef";
    char line[UUID_LINE];
    uint64_t random[2] = { random_u64(), random_u64() };
    uint8_t bytes[sizeof(random)];
    memcpy(bytes, random, sizeof(bytes));
    bytes[6] = (bytes[6] & 0x0F) | 0x40;        /* version 4: random */
    bytes[8] = (bytes[8] & 0x3F) | 0x80;        /* the RFC's variant */
    char *p = line;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *p++ = '-';
        *p++ = digits[bytes[i] >> 4];
        *p++ = digits[bytes[i] & 0x0F];
    }
    *p = '\n';
    if (offset >= sizeof(line)) return 0;
    if (length > sizeof(line) - offset) length = sizeof(line) - offset;
    memcpy(buffer, line + offset, length);
    return (int64_t)length;
}

static const struct devfs_device uuid_device = {
    .name = "uuid", .read = uuid_read, .size = uuid_size,
};

static int uuid_init(void) {
    return devfs_add(&uuid_device);
}

static void uuid_exit(void) {
    devfs_remove(&uuid_device);
}

MODULE("uuid", "Random UUIDs from /dev/uuid", uuid_init, uuid_exit);
