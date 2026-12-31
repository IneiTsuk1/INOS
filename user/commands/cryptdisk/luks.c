#include "luks.h"
#include "../../../kernel/security/crypto/aes.h"
#include "hash.h"
#include "json.h"
#include "libc.h"
#include "sys/random.h"

#define SECTOR 512
#define STRIPES_MOST 8000
#define OUT_OF_MEMORY "there is not enough memory"
#define UNREADABLE "it cannot be read"
#define DAMAGED "its header is damaged"

const char luks_wrong[] = "that is not its passphrase";

static uint16_t big16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t big32(const uint8_t *p) { return (uint32_t)big16(p) << 16 | big16(p + 2); }
static uint64_t big64(const uint8_t *p) { return (uint64_t)big32(p) << 32 | big32(p + 4); }
static void put_big64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (56 - 8 * i)); }

/* In pieces that the disk takes. */
static bool transfer(const struct luks_disk *disk, bool write, uint64_t sector, uint64_t count, uint8_t *data) {
    while (count > 0) {
        uint32_t n = count < 128 ? (uint32_t)count : 128;
        if (!disk->transfer(disk->context, write, sector, n, data)) return false;
        sector += n;
        count -= n;
        data += (size_t)n * SECTOR;
    }
    return true;
}

/* A text field that ends with a '\0', or fills its place. */
static void take_text(const uint8_t *from, size_t length, char *out) {
    memcpy(out, from, length);
    out[length] = '\0';
}

/* ---- Keys, split and joined ------------------------------------------------------------ */

/* The key is kept as many stripes as long, so that wiping a small part of them, which is
   all that one can be sure of on a disk, loses all of it. */
static void diffuse(const struct hash_kind *h, uint8_t *data, size_t length) {
    uint8_t digest[HASH_MOST], in[4 + HASH_MOST];
    for (size_t at = 0, i = 0; at < length; at += h->bytes, i++) {
        size_t n = length - at < h->bytes ? length - at : h->bytes;
        for (int k = 0; k < 4; k++) in[k] = (uint8_t)(i >> (24 - 8 * k));
        memcpy(in + 4, data + at, n);
        hash_all(h, in, 4 + n, digest);
        memcpy(data + at, digest, n);
    }
    wipe(digest, sizeof(digest));
    wipe(in, sizeof(in));
}

static void join(const struct hash_kind *h, const uint8_t *stripes, uint32_t count, size_t length, uint8_t *key) {
    memset(key, 0, length);
    for (uint32_t s = 0; s < count; s++) {
        if (s > 0) diffuse(h, key, length);
        for (size_t i = 0; i < length; i++) key[i] ^= stripes[s * length + i];
    }
}

static bool random_all(void *out, size_t length) {
    for (uint8_t *at = out; length > 0; ) {
        ssize_t n = getrandom(at, length < 256 ? length : 256, 0);
        if (n <= 0) return false;
        at += n;
        length -= (size_t)n;
    }
    return true;
}

/* `stripes` has room for `count` times `length`. */
static bool split(const struct hash_kind *h, const uint8_t *key, uint32_t count, size_t length, uint8_t *stripes) {
    uint8_t sum[LUKS_KEY_MOST] = { 0 };
    if (!random_all(stripes, (count - 1) * length)) return false;
    for (uint32_t s = 0; s < count - 1; s++) {
        for (size_t i = 0; i < length; i++) sum[i] ^= stripes[s * length + i];
        diffuse(h, sum, length);
    }
    for (size_t i = 0; i < length; i++) stripes[(count - 1) * length + i] = sum[i] ^ key[i];
    wipe(sum, sizeof(sum));
    return true;
}

/* ---- One slot ------------------------------------------------------------------------------ */

enum kdf { KDF_PBKDF2, KDF_ARGON2I, KDF_ARGON2ID };

/* What a header says about one passphrase. */
struct slot {
    enum kdf kdf;
    const struct hash_kind *kdf_hash, *split_hash;
    uint32_t times, kib, lanes;
    uint8_t salt[64];
    size_t salt_bytes;
    uint64_t at, area_sectors;              /* where the stripes are */
    uint32_t stripes;
    size_t key_bytes, area_key_bytes;       /* the disk's key, and that of the stripes */
};

/* How to know the right key. */
struct digest {
    const struct hash_kind *hash;
    uint32_t times;
    uint8_t salt[64], value[HASH_MOST];
    size_t salt_bytes, bytes;
};

static size_t stripe_bytes(const struct slot *s) {
    return (s->stripes * s->key_bytes + SECTOR - 1) / SECTOR * SECTOR;
}

/* Encrypt or decrypt a slot's stripes with what the passphrase gives. */
static const char *code_stripes(const struct slot *s, const char *passphrase, bool encrypt, uint8_t *stripes) {
    static struct aes_xts keys;
    uint8_t key[LUKS_KEY_MOST];
    if (s->kdf == KDF_PBKDF2) {
        pbkdf2(s->kdf_hash, passphrase, strlen(passphrase), s->salt, s->salt_bytes, s->times, key, s->area_key_bytes);
    } else if (!argon2(s->kdf == KDF_ARGON2I ? ARGON2I : ARGON2ID, s->times, s->kib, s->lanes, passphrase, strlen(passphrase),
                       s->salt, s->salt_bytes, key, s->area_key_bytes)) {
        static char said[80];
        snprintf(said, sizeof(said), "finding its key takes %u MiB of memory, which are not free", (s->kib + 1023) / 1024);
        return said;
    }
    aes_xts_set_key(&keys, key, s->area_key_bytes);
    for (size_t i = 0; i < stripe_bytes(s) / SECTOR; i++) aes_xts_sector(&keys, encrypt, i, stripes + i * SECTOR, SECTOR);
    wipe(&keys, sizeof(keys));
    wipe(key, sizeof(key));
    return NULL;
}

static bool is_right(const struct digest *d, const uint8_t *key, size_t key_bytes) {
    uint8_t made[HASH_MOST], differs = 0;
    pbkdf2(d->hash, key, key_bytes, d->salt, d->salt_bytes, d->times, made, d->bytes);
    for (size_t i = 0; i < d->bytes; i++) differs |= made[i] ^ d->value[i];
    return differs == 0;
}

/* NULL if the passphrase is this slot's: then `key` is the disk's. */
static const char *try_slot(const struct luks_disk *disk, const struct slot *s, const struct digest *d, const char *passphrase,
                            uint8_t *key) {
    size_t bytes = stripe_bytes(s);
    if (s->at > disk->sectors || bytes / SECTOR > disk->sectors - s->at) return DAMAGED;
    uint8_t *stripes = malloc(bytes);
    if (stripes == NULL) return OUT_OF_MEMORY;
    const char *wrong = transfer(disk, false, s->at, bytes / SECTOR, stripes) ? NULL : UNREADABLE;
    if (!wrong) wrong = code_stripes(s, passphrase, false, stripes);
    if (!wrong) {
        join(s->split_hash, stripes, s->stripes, s->key_bytes, key);
        if (!is_right(d, key, s->key_bytes)) wrong = luks_wrong;
    }
    wipe(stripes, bytes);
    free(stripes);
    return wrong;
}

/* Numbers that a header may have, and no others. */
static bool slot_ok(const struct slot *s) {
    return s->split_hash && (s->kdf != KDF_PBKDF2 || s->kdf_hash) && s->times > 0 && s->stripes > 0 && s->stripes <= STRIPES_MOST &&
           (s->key_bytes == 32 || s->key_bytes == 64) && (s->area_key_bytes == 32 || s->area_key_bytes == 64);
}

/* ---- Version 1 -------------------------------------------------------------------------------- */

#define V1_BYTES 592
#define V1_SLOTS 8
#define V1_SLOT_USED 0x00AC71F3

static const char *open_v1(const struct luks_disk *disk, const uint8_t *h, const char *passphrase, struct luks_opened *out) {
    char cipher[33], mode[33], hash[33];
    take_text(h + 8, 32, cipher);
    take_text(h + 40, 32, mode);
    take_text(h + 72, 32, hash);
    if (strcmp(cipher, "aes") != 0 || strcmp(mode, "xts-plain64") != 0) return "it uses a cipher that INOS does not know: only aes-xts-plain64";
    const struct hash_kind *kind = hash_find(hash);
    if (kind == NULL) return "it uses a hash that INOS does not know";
    out->start = big32(h + 104);
    out->key_bytes = big32(h + 108);
    out->first = 0;
    out->sector_size = SECTOR;
    if (out->start >= disk->sectors) return DAMAGED;
    out->sectors = disk->sectors - out->start;
    struct digest d = { .hash = kind, .times = big32(h + 164), .salt_bytes = 32, .bytes = 20 };
    memcpy(d.value, h + 112, 20);
    memcpy(d.salt, h + 132, 32);
    if (d.times == 0) return DAMAGED;
    const char *wrong = "it has no passphrase";
    for (int i = 0; i < V1_SLOTS; i++) {
        const uint8_t *p = h + 208 + 48 * i;
        if (big32(p) != V1_SLOT_USED) continue;
        struct slot s = { .kdf = KDF_PBKDF2, .kdf_hash = kind, .split_hash = kind, .times = big32(p + 4), .salt_bytes = 32,
                          .at = big32(p + 40), .stripes = big32(p + 44), .key_bytes = out->key_bytes, .area_key_bytes = out->key_bytes };
        memcpy(s.salt, p + 8, 32);
        if (!slot_ok(&s)) return DAMAGED;
        wrong = try_slot(disk, &s, &d, passphrase, out->key);
        if (wrong == NULL) return NULL;
    }
    return wrong;
}

/* ---- Version 2 --------------------------------------------------------------------------------- */

#define V2_BINARY 4096
#define V2_JSON_MOST (4 << 20)
#define V2_CHECKSUM 448

/* Bytes from base64. How many, or 0. */
static size_t from_base64(const char *value, uint8_t *out, size_t most) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char text[140];
    uint32_t bits = 0;
    int have = 0;
    size_t n = 0;
    if (!json_text(value, text, sizeof(text))) return 0;
    for (const char *p = text; *p && *p != '='; p++) {
        const char *digit = strchr(digits, *p);
        if (digit == NULL) return 0;
        bits = bits << 6 | (uint32_t)(digit - digits);
        have += 6;
        if (have < 8) continue;
        have -= 8;
        if (n == most) return 0;
        out[n++] = (uint8_t)(bits >> have);
    }
    return n;
}

static void to_base64(const uint8_t *data, size_t length, char *out) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < length; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16 | (i + 1 < length ? (uint32_t)data[i + 1] << 8 : 0) | (i + 2 < length ? data[i + 2] : 0);
        for (int k = 0; k < 4; k++) *out++ = i + (size_t)k > length ? '=' : digits[v >> (18 - 6 * k) & 63];
    }
    *out = '\0';
}

static bool small_number(const char *object, const char *name, uint32_t *out) {
    uint64_t n;
    if (!json_number(json_get(object, name), &n) || n > UINT32_MAX) return false;
    *out = (uint32_t)n;
    return true;
}

static bool text_is(const char *object, const char *name, const char *wanted) {
    char text[40];
    return json_text(json_get(object, name), text, sizeof(text)) && strcmp(text, wanted) == 0;
}

static const struct hash_kind *hash_of(const char *object) {
    char name[40];
    return json_text(json_get(object, "hash"), name, sizeof(name)) ? hash_find(name) : NULL;
}

/* Is `name` in the array of names called `list`? */
static bool lists(const char *object, const char *list, const char *name) {
    const char *all = json_get(object, list);
    char one[40];
    for (const char *v = NULL; all && (v = json_next(all, v, NULL, 0)) != NULL; ) {
        if (json_text(v, one, sizeof(one)) && strcmp(one, name) == 0) return true;
    }
    return false;
}

/* One of the two headers, at `at`: its JSON text, to be freed, or NULL if it is not whole. */
static char *read_v2(const struct luks_disk *disk, uint64_t at, const char *magic, uint64_t *number) {
    uint8_t binary[V2_BINARY], wanted[HASH_MOST], sum[HASH_MOST];
    char name[33];
    if (at + V2_BINARY > disk->sectors * SECTOR || !transfer(disk, false, at / SECTOR, V2_BINARY / SECTOR, binary)) return NULL;
    uint64_t size = big64(binary + 8);
    if (memcmp(binary, magic, 6) != 0 || big16(binary + 6) != 2 || big64(binary + 256) != at || size <= V2_BINARY ||
        size > V2_JSON_MOST + V2_BINARY || size % 4096 || size > disk->sectors * SECTOR - at) return NULL;
    size_t length = (size_t)size - V2_BINARY;
    char *text = malloc(length + 1);
    if (text == NULL) return NULL;
    take_text(binary + 72, 32, name);
    const struct hash_kind *h = hash_find(name);
    bool ok = h && transfer(disk, false, (at + V2_BINARY) / SECTOR, length / SECTOR, (uint8_t *)text);
    if (ok) {
        uint8_t *all = malloc((size_t)size);
        memcpy(wanted, binary + V2_CHECKSUM, h->bytes);
        memset(binary + V2_CHECKSUM, 0, 64);
        ok = all != NULL;
        if (ok) {
            memcpy(all, binary, V2_BINARY);
            memcpy(all + V2_BINARY, text, length);
            hash_all(h, all, (size_t)size, sum);
            ok = memcmp(sum, wanted, h->bytes) == 0;
        }
        free(all);
    }
    text[length] = '\0';
    if (!ok || !json_check(text)) {
        free(text);
        return NULL;
    }
    *number = big64(binary + 16);
    return text;
}

/* The newest whole header. When one was being changed as the power went, it is the other. */
static char *find_v2(const struct luks_disk *disk) {
    uint64_t first = 0, second = 0;
    char *text = read_v2(disk, 0, "LUKS\xBA\xBE", &first), *other = NULL;
    /* The second is where the first ends, for one of the sizes there are. */
    for (uint64_t at = 16384; at <= V2_JSON_MOST && other == NULL; at *= 2) other = read_v2(disk, at, "SKUL\xBA\xBE", &second);
    if (text == NULL || (other && second > first)) {
        free(text);
        return other;
    }
    free(other);
    return text;
}

static bool read_slot(const char *json, struct slot *s) {
    const char *kdf = json_get(json, "kdf"), *af = json_get(json, "af"), *area = json_get(json, "area");
    uint32_t key_bytes, area_key_bytes;
    uint64_t offset, size;
    char kind[40];
    memset(s, 0, sizeof(*s));
    if (!text_is(json, "type", "luks2") || !text_is(af, "type", "luks1") || !text_is(area, "encryption", "aes-xts-plain64") ||
        !small_number(json, "key_size", &key_bytes) || !small_number(area, "key_size", &area_key_bytes) ||
        !small_number(af, "stripes", &s->stripes) || !json_number(json_get(area, "offset"), &offset) ||
        !json_number(json_get(area, "size"), &size) || offset % SECTOR || !json_text(json_get(kdf, "type"), kind, sizeof(kind))) return false;
    s->key_bytes = key_bytes;
    s->area_key_bytes = area_key_bytes;
    s->split_hash = hash_of(af);
    s->at = offset / SECTOR;
    s->salt_bytes = from_base64(json_get(kdf, "salt"), s->salt, sizeof(s->salt));
    if (strcmp(kind, "pbkdf2") == 0) {
        s->kdf_hash = hash_of(kdf);
        if (!small_number(kdf, "iterations", &s->times)) return false;
    } else if (strcmp(kind, "argon2i") == 0 || strcmp(kind, "argon2id") == 0) {
        s->kdf = strcmp(kind, "argon2i") == 0 ? KDF_ARGON2I : KDF_ARGON2ID;
        if (!small_number(kdf, "time", &s->times) || !small_number(kdf, "memory", &s->kib) || !small_number(kdf, "cpus", &s->lanes)) return false;
    } else {
        return false;
    }
    return s->salt_bytes > 0 && slot_ok(s) && stripe_bytes(s) <= size;
}

static bool read_digest(const char *json, struct digest *d) {
    memset(d, 0, sizeof(*d));
    d->hash = hash_of(json);
    d->salt_bytes = from_base64(json_get(json, "salt"), d->salt, sizeof(d->salt));
    d->bytes = from_base64(json_get(json, "digest"), d->value, sizeof(d->value));
    return text_is(json, "type", "pbkdf2") && d->hash && small_number(json, "iterations", &d->times) && d->times > 0 &&
           d->salt_bytes > 0 && d->bytes >= 16;
}

/* The part of the disk with the data. There can be more than one only while something
   changes the disk's cipher, which we leave to who began it. */
static const char *read_segment(const struct luks_disk *disk, const char *json, char *name, size_t size, struct luks_opened *out) {
    const char *all = json_get(json, "segments"), *s = all ? json_next(all, NULL, name, size) : NULL;
    uint64_t offset, length;
    if (s == NULL) return DAMAGED;
    const char *needs = json_get(json_get(json, "config"), "requirements");
    if (needs) needs = json_get(needs, "mandatory");
    if (json_next(all, s, NULL, 0) || (needs && json_next(needs, NULL, NULL, 0))) return "it is being changed, or needs something that INOS does not know";
    if (!text_is(s, "type", "crypt") || json_get(s, "integrity") || !text_is(s, "encryption", "aes-xts-plain64")) {
        return "it uses a cipher that INOS does not know: only aes-xts-plain64";
    }
    if (!json_number(json_get(s, "offset"), &offset) || !json_number(json_get(s, "iv_tweak"), &out->first) ||
        !small_number(s, "sector_size", &out->sector_size) || offset % SECTOR || offset / SECTOR >= disk->sectors ||
        out->sector_size < SECTOR || out->sector_size > 4096 || (out->sector_size & (out->sector_size - 1))) return DAMAGED;
    out->start = offset / SECTOR;
    out->sectors = disk->sectors - out->start;
    if (json_number(json_get(s, "size"), &length)) {
        if (length == 0 || length / SECTOR > out->sectors) return DAMAGED;
        out->sectors = length / SECTOR;
    }
    out->sectors -= out->sectors % (out->sector_size / SECTOR);
    return out->sectors ? NULL : DAMAGED;
}

static const char *open_v2(const struct luks_disk *disk, const char *passphrase, struct luks_opened *out) {
    char *json = find_v2(disk), segment[40], name[40], digest_name[40];
    if (json == NULL) return DAMAGED;
    const char *wrong = read_segment(disk, json, segment, sizeof(segment), out);
    const char *slots = json_get(json, "keyslots"), *digests = json_get(json, "digests"), *said = "it has no passphrase that INOS can check";
    bool failed = false;
    for (const char *v = NULL; !wrong && slots && (v = json_next(slots, v, name, sizeof(name))) != NULL; ) {
        struct slot s;
        struct digest d;
        if (!read_slot(v, &s)) continue;            /* another kind: a key card, for one */
        bool have = false;
        for (const char *g = NULL; digests && !have && (g = json_next(digests, g, digest_name, sizeof(digest_name))) != NULL; ) {
            have = lists(g, "keyslots", name) && lists(g, "segments", segment) && read_digest(g, &d);
        }
        if (!have) continue;
        const char *answer = try_slot(disk, &s, &d, passphrase, out->key);
        out->key_bytes = s.key_bytes;
        if (answer == NULL) {
            free(json);
            return NULL;
        }
        if (!failed) said = answer;                 /* that one could not be tried matters more */
        failed = failed || answer != luks_wrong;
    }
    free(json);
    return wrong ? wrong : said;
}

const char *luks_open(const struct luks_disk *disk, const char *passphrase, struct luks_opened *out) {
    uint8_t h[1024];
    memset(out, 0, sizeof(*out));
    if (disk->sectors < 8) return "it is no encrypted disk";
    if (!transfer(disk, false, 0, 2, h)) return UNREADABLE;
    const char *wrong;
    if (memcmp(h, "LUKS\xBA\xBE", 6) == 0 && big16(h + 6) == 1) wrong = open_v1(disk, h, passphrase, out);
    else if (memcmp(h, "LUKS\xBA\xBE", 6) == 0 && big16(h + 6) != 2) wrong = "it is of a newer kind than INOS knows";
    else {                                          /* also if the first header is lost: there are two */
        wrong = open_v2(disk, passphrase, out);
        if (wrong && memcmp(h, "LUKS", 4) != 0 && strcmp(wrong, DAMAGED) == 0) wrong = "it is no encrypted disk";
    }
    if (wrong) wipe(out, sizeof(*out));
    return wrong;
}

/* ---- A new one ----------------------------------------------------------------------------------- */

#define NEW_HEADER   16384              /* each of the two */
#define NEW_STRIPES  4000
#define NEW_KEY      64                 /* AES-256 */
#define NEW_TIMES    4                  /* argon2id's passes, the least that cryptsetup takes */
#define NEW_CHECKS   1000               /* the digest is of a random key: nobody can guess that */

static const char *write_header(const struct luks_disk *disk, uint64_t at, const char *json, const char *uuid) {
    uint8_t *all = calloc(1, NEW_HEADER), sum[HASH_MOST];
    if (all == NULL) return OUT_OF_MEMORY;
    memcpy(all, at ? "SKUL\xBA\xBE" : "LUKS\xBA\xBE", 6);
    all[7] = 2;
    put_big64(all + 8, NEW_HEADER);
    put_big64(all + 16, 1);
    memcpy(all + 72, "sha256", 6);
    bool ok = random_all(all + 104, 64);
    memcpy(all + 168, uuid, strlen(uuid));
    put_big64(all + 256, at);
    memcpy(all + V2_BINARY, json, strlen(json));
    hash_all(hash_find("sha256"), all, NEW_HEADER, sum);
    memcpy(all + V2_CHECKSUM, sum, 32);
    ok = ok && transfer(disk, true, at / SECTOR, NEW_HEADER / SECTOR, all);
    free(all);
    return ok ? NULL : "it cannot be written";
}

const char *luks_format(const struct luks_disk *disk, const char *passphrase, uint32_t kib, struct luks_opened *out) {
    const struct hash_kind *sha = hash_find("sha256");
    /* As cryptsetup lays it out: 16 MiB for headers and slots; on a small disk, less. */
    uint64_t start = disk->sectors >= 256 * 2048 ? 16 << 20 : 1 << 20;
    if (disk->sectors < 3 * 2048) return "it is too small: 3 MiB is the least";
    memset(out, 0, sizeof(*out));
    *out = (struct luks_opened){ .start = start / SECTOR, .sector_size = SECTOR, .key_bytes = NEW_KEY };
    out->sectors = (disk->sectors - out->start) / 8 * 8;
    struct slot s = { .kdf = KDF_ARGON2ID, .split_hash = sha, .times = NEW_TIMES, .kib = kib, .lanes = 1, .salt_bytes = 32,
                      .at = 2 * NEW_HEADER / SECTOR, .stripes = NEW_STRIPES, .key_bytes = NEW_KEY, .area_key_bytes = NEW_KEY };
    struct digest d = { .hash = sha, .times = NEW_CHECKS, .salt_bytes = 32, .bytes = 32 };
    uint8_t id[16];
    size_t bytes = stripe_bytes(&s), area = (bytes + 4095) / 4096 * 4096;
    uint8_t *stripes = calloc(1, area);
    char *json = malloc(NEW_HEADER - V2_BINARY);
    const char *wrong = stripes && json ? NULL : OUT_OF_MEMORY;
    if (!wrong && !(random_all(out->key, NEW_KEY) && random_all(s.salt, 32) && random_all(d.salt, 32) && random_all(id, 16) &&
                    split(sha, out->key, NEW_STRIPES, NEW_KEY, stripes))) wrong = "there are no random numbers";
    if (!wrong) wrong = code_stripes(&s, passphrase, true, stripes);
    if (!wrong) {
        char slot_salt[48], digest_salt[48], value[48], uuid[40];
        pbkdf2(sha, out->key, NEW_KEY, d.salt, 32, d.times, d.value, 32);
        to_base64(s.salt, 32, slot_salt);
        to_base64(d.salt, 32, digest_salt);
        to_base64(d.value, 32, value);
        id[6] = (uint8_t)((id[6] & 0x0F) | 0x40);               /* a random UUID (RFC 9562) */
        id[8] = (uint8_t)((id[8] & 0x3F) | 0x80);
        for (int i = 0, n = 0; i < 16; i++) {
            n += snprintf(uuid + n, sizeof(uuid) - (size_t)n, "%s%02x", i == 4 || i == 6 || i == 8 || i == 10 ? "-" : "", id[i]);
        }
        snprintf(json, NEW_HEADER - V2_BINARY,
                 "{\"keyslots\":{\"0\":{\"type\":\"luks2\",\"key_size\":%d,\"af\":{\"type\":\"luks1\",\"stripes\":%d,\"hash\":\"sha256\"},"
                 "\"area\":{\"type\":\"raw\",\"offset\":\"%d\",\"size\":\"%lu\",\"encryption\":\"aes-xts-plain64\",\"key_size\":%d},"
                 "\"kdf\":{\"type\":\"argon2id\",\"time\":%u,\"memory\":%u,\"cpus\":1,\"salt\":\"%s\"}}},\"tokens\":{},"
                 "\"segments\":{\"0\":{\"type\":\"crypt\",\"offset\":\"%lu\",\"size\":\"dynamic\",\"iv_tweak\":\"0\","
                 "\"encryption\":\"aes-xts-plain64\",\"sector_size\":%d}},"
                 "\"digests\":{\"0\":{\"type\":\"pbkdf2\",\"keyslots\":[\"0\"],\"segments\":[\"0\"],\"hash\":\"sha256\","
                 "\"iterations\":%u,\"salt\":\"%s\",\"digest\":\"%s\"}},"
                 "\"config\":{\"json_size\":\"%d\",\"keyslots_size\":\"%lu\"}}",
                 NEW_KEY, NEW_STRIPES, 2 * NEW_HEADER, (unsigned long)area, NEW_KEY, NEW_TIMES, kib, slot_salt,
                 (unsigned long)start, SECTOR, NEW_CHECKS, digest_salt, value, NEW_HEADER - V2_BINARY,
                 (unsigned long)(start - 2 * NEW_HEADER));
        /* The first header last: until then it is no encrypted disk. And first nothing,
           where the slots of an earlier one may be. */
        static uint8_t nothing[64 * 1024];
        for (uint64_t at = 0; !wrong && at < out->start; at += sizeof(nothing) / SECTOR) {
            if (!transfer(disk, true, at, sizeof(nothing) / SECTOR, nothing)) wrong = "it cannot be written";
        }
        if (!wrong && !transfer(disk, true, s.at, area / SECTOR, stripes)) wrong = "it cannot be written";
        if (!wrong) wrong = write_header(disk, NEW_HEADER, json, uuid);
        if (!wrong) wrong = write_header(disk, 0, json, uuid);
    }
    if (stripes) wipe(stripes, area);
    free(stripes);
    free(json);
    if (wrong) wipe(out, sizeof(*out));
    return wrong;
}
