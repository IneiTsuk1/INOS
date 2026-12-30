#include "libc.h"
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include "net.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"
#include "psa/crypto.h"
#include "stream.h"
#include "trust.h"

#define LOOK_MS      200                /* how often to look whether to stop */
#define HANDSHAKE_MS 20000              /* the server gets so long for all of it */

/* What our own functions tell Mbed TLS, which hands it on to us: numbers that it does not use. */
#define ERROR_STOPPED (-0x7FF1)
#define ERROR_GONE    (-0x7FF2)

struct stream {
    int fd;
    const volatile bool *stop;
    int64_t until;                      /* when to give up waiting */
    bool secure;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config config;
};

/* ---- What Mbed TLS asks of the system ------------------------------------------------ */

mbedtls_ms_time_t mbedtls_ms_time(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (mbedtls_ms_time_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *t, struct tm *out) {
    return gmtime_r(t, out);
}

/* Every random number comes from the kernel. */
psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *context,
                                             uint8_t *out, size_t size, size_t *length) {
    (void)context;
    for (size_t at = 0; at < size; ) {
        ssize_t n = getrandom(out + at, size - at, 0);
        if (n <= 0) return PSA_ERROR_INSUFFICIENT_ENTROPY;
        at += (size_t)n;
    }
    *length = size;
    return PSA_SUCCESS;
}

/* ---- The socket ------------------------------------------------------------------------ */

/* Wait until something can be read. 1: it can (or the end can); else a STREAM_ number. */
static int wait_for(struct stream *s) {
    for (;;) {
        if (s->stop && *s->stop) return STREAM_STOPPED;
        int64_t left = s->until - mbedtls_ms_time();
        struct pollfd p = { .fd = s->fd, .events = POLLIN };
        if (poll(&p, 1, left <= 0 ? 0 : left < LOOK_MS ? (int)left : LOOK_MS) > 0) return 1;
        if (left <= 0) return STREAM_QUIET;
    }
}

static int receive(void *arg, unsigned char *data, size_t size) {
    struct stream *s = arg;
    int waited = wait_for(s);
    if (waited == STREAM_STOPPED) return ERROR_STOPPED;
    if (waited == STREAM_QUIET) return MBEDTLS_ERR_SSL_TIMEOUT;
    ssize_t n = read(s->fd, data, size);
    return n < 0 ? ERROR_GONE : (int)n;
}

static int send_all(void *arg, const unsigned char *data, size_t size) {
    struct stream *s = arg;
    if (s->stop && *s->stop) return ERROR_STOPPED;
    ssize_t n = write(s->fd, data, size);
    return n <= 0 ? ERROR_GONE : (int)n;
}

/* ---- Opening --------------------------------------------------------------------------- */

/* Why the certificate is no good. The worst comes first: who shows one
   for another name may be anybody, and then its date does not matter. */
static const char *certificate_problem(uint32_t flags) {
    if (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED) return "nobody that this computer trusts vouches for it";
    if (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH) return "its certificate is for another name";
    if (flags & (MBEDTLS_X509_BADCERT_BAD_MD | MBEDTLS_X509_BADCERT_BAD_PK | MBEDTLS_X509_BADCERT_BAD_KEY)) return "its certificate is too easy to forge";
    if (flags & MBEDTLS_X509_BADCERT_EXPIRED) return "its certificate has expired, or this computer's clock is wrong";
    if (flags & MBEDTLS_X509_BADCERT_FUTURE) return "its certificate is not good yet, or this computer's clock is wrong";
    return "its certificate is not good";
}

static bool start_crypto(void) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    bool ok = psa_crypto_init() == PSA_SUCCESS;     /* does nothing the second time */
    pthread_mutex_unlock(&lock);
    return ok;
}

static bool shake_hands(struct stream *s, const char *host, char *problem, size_t size) {
    static const char *const protocols[] = { "http/1.1", NULL };
    if (trust_load() == 0) {
        snprintf(problem, size, "There are no certificates in " TRUST_DIR " to check a server with.");
        return false;
    }
    int error = start_crypto() ? 0 : MBEDTLS_ERR_SSL_ALLOC_FAILED;
    if (error == 0) error = mbedtls_ssl_config_defaults(&s->config, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (error == 0) {
        mbedtls_ssl_conf_authmode(&s->config, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_cb(&s->config, trust_find, NULL);
        error = mbedtls_ssl_conf_alpn_protocols(&s->config, protocols);
    }
    if (error == 0) error = mbedtls_ssl_setup(&s->ssl, &s->config);
    if (error == 0) error = mbedtls_ssl_set_hostname(&s->ssl, host);
    if (error == 0) {
        mbedtls_ssl_set_bio(&s->ssl, s, send_all, receive, NULL);
        s->until = mbedtls_ms_time() + HANDSHAKE_MS;
        error = mbedtls_ssl_handshake(&s->ssl);
    }
    if (error == 0) return true;
    uint32_t flags = mbedtls_ssl_get_verify_result(&s->ssl);
    if (error == ERROR_STOPPED) snprintf(problem, size, "Stopped.");
    else if (error == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED && flags != 0 && flags != UINT32_MAX) {
        snprintf(problem, size, "This may not be %.100s: %s.", host, certificate_problem(flags));
    } else if (error == MBEDTLS_ERR_SSL_TIMEOUT) snprintf(problem, size, "%.100s does not answer.", host);
    else if (error == ERROR_GONE || error == MBEDTLS_ERR_SSL_CONN_EOF) snprintf(problem, size, "%.100s ended the connection.", host);
    else if (error == MBEDTLS_ERR_SSL_ALLOC_FAILED) snprintf(problem, size, "There is not enough memory for it.");
    else snprintf(problem, size, "No secure connection to %.100s was possible (error -0x%x).", host, (unsigned)-error);
    return false;
}

struct stream *stream_open(const char *host, int port, bool secure, const volatile bool *stop,
                           char *problem, size_t size, bool *refused) {
    struct net_address address;
    if (refused) *refused = false;
    const char *wrong = resolve_address(host, &address);
    if (wrong) {
        snprintf(problem, size, "%.100s was not found: %s.", host, wrong);
        return NULL;
    }
    address.port = (uint16_t)port;
    struct stream *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        snprintf(problem, size, "There is not enough memory for it.");
        return NULL;
    }
    s->stop = stop;
    s->secure = secure;
    mbedtls_ssl_init(&s->ssl);
    mbedtls_ssl_config_init(&s->config);
    s->fd = socket(SOCKET_TCP);
    bool ok = false;
    if (s->fd < 0) snprintf(problem, size, "This program may not use the network.");
    else if (stop && *stop) snprintf(problem, size, "Stopped.");
    else if (connect(s->fd, &address) < 0) {
        snprintf(problem, size, "%.100s does not answer.", host);
        if (refused) *refused = true;
    } else ok = !secure || shake_hands(s, host, problem, size);
    if (ok) return s;
    s->secure = false;                          /* there is nobody to say goodbye to */
    stream_close(s);
    return NULL;
}

/* ---- Reading and writing ------------------------------------------------------------------ */

ssize_t stream_read(struct stream *s, void *data, size_t size, int quiet_ms) {
    s->until = mbedtls_ms_time() + quiet_ms;
    if (!s->secure) {
        int waited = wait_for(s);
        if (waited < 0) return waited;
        ssize_t n = read(s->fd, data, size);
        return n < 0 ? STREAM_BROKEN : n;
    }
    int n;
    do n = mbedtls_ssl_read(&s->ssl, data, size);
    while (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE || n == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET);
    if (n > 0) return n;
    if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return STREAM_END;
    if (n == 0 || n == MBEDTLS_ERR_SSL_CONN_EOF) return STREAM_CUT;
    if (n == MBEDTLS_ERR_SSL_TIMEOUT) return STREAM_QUIET;
    return n == ERROR_STOPPED ? STREAM_STOPPED : STREAM_BROKEN;
}

bool stream_write(struct stream *s, const void *data, size_t size) {
    const unsigned char *from = data;
    while (size > 0) {
        int n = s->secure ? mbedtls_ssl_write(&s->ssl, from, size) : send_all(s, from, size);
        if (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (n <= 0) return false;
        from += n;
        size -= (size_t)n;
    }
    return true;
}

void stream_close(struct stream *s) {
    if (s == NULL) return;
    if (s->secure) mbedtls_ssl_close_notify(&s->ssl);
    if (s->fd >= 0) close(s->fd);
    mbedtls_ssl_free(&s->ssl);                  /* and wipes the keys */
    mbedtls_ssl_config_free(&s->config);
    free(s);
}

const char *stream_version(const struct stream *s) {
    return s->secure ? mbedtls_ssl_get_version(&s->ssl) : NULL;
}

int stream_authorities(void) {
    return trust_load();
}
