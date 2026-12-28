#include "appsign.h"
#include "libc.h"

/* ---- Keys -------------------------------------------------------------------------------- */

static int digit(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* The modulus in hexadecimal, on as many lines as it takes. Lines that start
   with '#' are comments. */
bool appsign_key(const char *name, struct appsign_key *out) {
    char path[96], line[256];
    size_t digits = 0;
    bool good = true;
    memset(out, 0, sizeof(*out));
    if (name[0] == '\0' || name[0] == '.' || strchr(name, '/') ||
        snprintf(out->name, sizeof(out->name), "%s", name) >= (int)sizeof(out->name)) return false;
    snprintf(path, sizeof(path), APPSIGN_KEYS "/%s" APPSIGN_KEY_END, name);
    FILE *f = fopen(path, "re");
    if (f == NULL) return false;
    while (good && fgets(line, sizeof(line), f)) {
        if (line[0] == '#') continue;
        for (const char *p = line; *p && good; p++) {
            if (isspace((unsigned char)*p)) continue;
            int value = digit(tolower((unsigned char)*p));
            good = value >= 0 && digits < 2 * sizeof(out->modulus);
            if (!good) break;
            out->modulus[digits / 2] = (uint8_t)(out->modulus[digits / 2] << 4 | value);
            digits++;
        }
    }
    fclose(f);
    out->size = digits / 2;
    if (!good || digits % 2 || out->size < RSA_MIN_SIZE || out->size % 8) return false;
    sha256(out->modulus, out->size, out->id);
    return true;
}

bool appsign_find(const uint8_t *id, size_t length, struct appsign_key *out) {
    char name[32];
    bool found = false;
    DIR *d = opendir(APPSIGN_KEYS);
    if (d == NULL || length > SHA256_SIZE) {
        if (d) closedir(d);
        return false;
    }
    for (struct dirent *e; !found && (e = readdir(d)) != NULL; ) {
        size_t n = strlen(e->d_name), end = strlen(APPSIGN_KEY_END);
        if (n <= end || n - end >= sizeof(name) || strcmp(e->d_name + n - end, APPSIGN_KEY_END) != 0) continue;
        snprintf(name, sizeof(name), "%.*s", (int)(n - end), e->d_name);
        found = appsign_key(name, out) && memcmp(out->id, id, length) == 0;
    }
    closedir(d);
    return found;
}

/* ---- Signatures -------------------------------------------------------------------------- */

/* Could `size` bytes that end with this trailer be signed? NONE, BAD, or GOOD:
   then the signature is to be looked at. */
static enum appsign look_at_trailer(const struct appsign_trailer *t, const char *magic, uint64_t size) {
    if (memcmp(t->magic, magic, sizeof(t->magic)) != 0) return APPSIGN_NONE;
    if (t->reserved != 0 || t->signature_size < RSA_MIN_SIZE || t->signature_size > RSA_MAX_SIZE ||
        size - sizeof(*t) < t->signature_size) return APPSIGN_BAD;
    return APPSIGN_GOOD;
}

/* `hash` has had all that comes before the signature. */
static enum appsign judge(struct sha256 *hash, const struct appsign_trailer *t, const uint8_t *signature, struct appsign_key *by) {
    uint8_t digest[SHA256_SIZE];
    if (!appsign_find(t->key, sizeof(t->key), by)) return APPSIGN_STRANGER;
    if (t->signature_size != by->size) return APPSIGN_BAD;
    sha256_update(hash, t, sizeof(*t));
    sha256_final(hash, digest);
    struct rsa_public_key key = { by->modulus, by->size };
    return rsa_verify_sha256(&key, signature, digest) ? APPSIGN_GOOD : APPSIGN_BAD;
}

enum appsign appsign_check_memory(const void *data, size_t size, const char *magic, struct appsign_key *by, uint64_t *content) {
    const uint8_t *bytes = data;
    struct appsign_trailer t;
    struct sha256 hash;
    if (size < sizeof(t)) return APPSIGN_NONE;
    memcpy(&t, bytes + size - sizeof(t), sizeof(t));
    enum appsign result = look_at_trailer(&t, magic, size);
    if (result != APPSIGN_GOOD) return result;
    *content = size - sizeof(t) - t.signature_size;
    sha256_init(&hash);
    sha256_update(&hash, bytes, *content);
    return judge(&hash, &t, bytes + *content, by);
}

static bool read_all(int fd, void *out, size_t size) {
    for (size_t done = 0; done < size; ) {
        ssize_t n = read(fd, (char *)out + done, size - done);
        if (n == 0) errno = EIO;                /* it was longer just now */
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

enum appsign appsign_check(int fd, const char *magic, struct appsign_key *by, uint64_t *content) {
    uint8_t buffer[4096], signature[RSA_MAX_SIZE];
    struct appsign_trailer t;
    struct sha256 hash;
    struct stat st;
    if (fstat(fd, &st) < 0) return APPSIGN_UNREADABLE;
    if (!S_ISREG(st.st_mode) || (uint64_t)st.st_size < sizeof(t)) return APPSIGN_NONE;
    uint64_t size = (uint64_t)st.st_size;
    if (lseek(fd, (off_t)(size - sizeof(t)), SEEK_SET) < 0 || !read_all(fd, &t, sizeof(t))) return APPSIGN_UNREADABLE;
    enum appsign result = look_at_trailer(&t, magic, size);
    if (result != APPSIGN_GOOD) return result;
    *content = size - sizeof(t) - t.signature_size;
    if (lseek(fd, 0, SEEK_SET) < 0) return APPSIGN_UNREADABLE;
    sha256_init(&hash);
    for (uint64_t left = *content; left > 0; ) {
        size_t n = left < sizeof(buffer) ? (size_t)left : sizeof(buffer);
        if (!read_all(fd, buffer, n)) return APPSIGN_UNREADABLE;
        sha256_update(&hash, buffer, n);
        left -= n;
    }
    if (!read_all(fd, signature, t.signature_size)) return APPSIGN_UNREADABLE;
    return judge(&hash, &t, signature, by);
}
