/* There are over a hundred authorities, and a connection needs one or two. So
   only the names are looked up in each certificate at first; Mbed TLS reads a
   whole one when somebody claims to be signed by it. */
#include "libc.h"
#include <dirent.h>
#include <pthread.h>
#include "mbedtls/asn1.h"
#include "mbedtls/base64.h"
#include "trust.h"

#define MAX_FILE (4 * 1024 * 1024)

struct authority {
    uint8_t *der;                       /* the certificate */
    size_t length;
    const uint8_t *name;                /* its owner's, in it */
    size_t name_length;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;    /* guards these until `loaded` */
static struct authority *authorities;
static int count, room;
static bool loaded;

/* Find the owner's name (RFC 5280, 4.1): the sixth thing in a certificate's
   first part, counting the version, which may be missing. */
static bool find_name(struct authority *a) {
    static const int before[] = {
        MBEDTLS_ASN1_INTEGER,                                   /* the serial number */
        MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE,       /* how it is signed */
        MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE,       /* by whom */
        MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE,       /* from when to when */
    };
    const int sequence = MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE;
    unsigned char *at = a->der, *end = a->der + a->length;
    size_t n;
    if (mbedtls_asn1_get_tag(&at, end, &n, sequence) != 0) return false;
    end = at + n;
    if (mbedtls_asn1_get_tag(&at, end, &n, sequence) != 0) return false;
    end = at + n;
    if (mbedtls_asn1_get_tag(&at, end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED) == 0) at += n;
    for (size_t i = 0; i < sizeof(before) / sizeof(before[0]); i++) {
        if (mbedtls_asn1_get_tag(&at, end, &n, before[i]) != 0) return false;
        at += n;
    }
    a->name = at;
    if (mbedtls_asn1_get_tag(&at, end, &n, sequence) != 0) return false;
    a->name_length = (size_t)(at + n - a->name);
    return true;
}

static void add(const char *text, size_t length) {
    struct authority a = { 0 };
    size_t size = length / 4 * 3 + 4;
    if (count == room) {
        int more = room ? room * 2 : 128;
        struct authority *bigger = realloc(authorities, (size_t)more * sizeof(*bigger));
        if (bigger == NULL) return;
        authorities = bigger;
        room = more;
    }
    unsigned char *der = malloc(size);
    if (der == NULL) return;
    a.der = der;
    if (mbedtls_base64_decode(der, size, &a.length, (const unsigned char *)text, length) == 0 && find_name(&a)) {
        authorities[count++] = a;
    } else free(der);
}

/* A .pem file: certificates between two lines each, and notes around them. */
static void read_file(const char *path) {
    static const char begin[] = "-----BEGIN CERTIFICATE-----", end[] = "-----END CERTIFICATE-----";
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char *text = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= MAX_FILE ? malloc((size_t)st.st_size + 1) : NULL;
    size_t length = 0;
    ssize_t n;
    while (text && length < (size_t)st.st_size && (n = read(fd, text + length, (size_t)st.st_size - length)) > 0) length += (size_t)n;
    close(fd);
    if (text == NULL) return;
    text[length] = '\0';
    for (const char *at = text; (at = strstr(at, begin)) != NULL; ) {
        at += strlen(begin);
        const char *stop = strstr(at, end);
        if (stop == NULL) break;
        add(at, (size_t)(stop - at));
        at = stop;
    }
    free(text);
}

int trust_load(void) {
    pthread_mutex_lock(&lock);
    DIR *dir = loaded ? NULL : opendir(TRUST_DIR);
    if (dir) {
        struct dirent *e;
        while ((e = readdir(dir)) != NULL) {
            char path[PATH_MAX];
            const char *dot = strrchr(e->d_name, '.');
            if (dot == NULL || strcmp(dot, ".pem") != 0) continue;
            if (snprintf(path, sizeof(path), TRUST_DIR "/%s", e->d_name) < (int)sizeof(path)) read_file(path);
        }
        closedir(dir);
        loaded = count > 0;                 /* else look again the next time */
    }
    int n = count;
    pthread_mutex_unlock(&lock);
    return n;
}

/* After trust_load nothing changes any more, so this needs no lock. */
int trust_find(void *unused, const mbedtls_x509_crt *child, mbedtls_x509_crt **found) {
    (void)unused;
    *found = NULL;
    for (int i = 0; i < count; i++) {
        const struct authority *a = &authorities[i];
        if (a->name_length != child->issuer_raw.len || memcmp(a->name, child->issuer_raw.p, a->name_length) != 0) continue;
        if (*found == NULL) {
            *found = malloc(sizeof(**found));
            if (*found == NULL) return MBEDTLS_ERR_X509_ALLOC_FAILED;
            mbedtls_x509_crt_init(*found);
        }
        /* Another one goes behind it. One that cannot be read is not there. */
        mbedtls_x509_crt_parse_der(*found, a->der, a->length);
    }
    if (*found && (*found)->raw.p == NULL) {
        mbedtls_x509_crt_free(*found);
        free(*found);
        *found = NULL;
    }
    return 0;
}
