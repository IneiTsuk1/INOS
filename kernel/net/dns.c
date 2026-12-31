#include "dns.h"
#include "udp.h"
#include "ipv6.h"
#include "mutex.h"
#include "packet.h"
#include "random.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "vfs.h"

/* A DNS message (RFC 1035): a 12-byte header, then questions and answers.
   All numbers are big-endian. */
struct dns_header {
    uint16_t id;                    /* ours, copied into the answer      */
    uint16_t flags;                 /* bit 15: answer; bits 0-3: result  */
    uint16_t questions;
    uint16_t answers;
    uint16_t authorities;
    uint16_t additionals;
} __attribute__((packed));

#define DNS_PORT 53
#define FLAG_RESPONSE 0x8000
#define FLAG_RECURSION_DESIRED 0x0100   /* "find it for me", not just "what do you know?" */
#define TYPE_A 1                        /* an IPv4 address */
#define TYPE_AAAA 28                    /* an IPv6 address */
#define CLASS_IN 1                      /* the Internet    */
#define TYPE_CNAME 5                    /* "that name is another name for this one" */
#define FLAG_TRUNCATED 0x0200           /* the answer did not fit in 512 bytes */

/* The answer we wait for. The net thread copies it here (got_answer). */
static struct {
    struct net_addr server;         /* whom we asked */
    uint16_t id;
    volatile bool arrived;
    size_t length;
    uint8_t data[512];              /* answers over UDP are at most 512 bytes */
} answer;
static struct mutex lookup_lock;    /* one lookup at a time */
static const char *last_error = "no error";

const char *dns_error(void) {
    return last_error;
}

static bool got_answer(void *context, struct net_addr from, uint16_t from_port, struct packet *p) {
    (void)context;
    const uint8_t *data = p->data;
    size_t length = p->length;
    if (!addr_equal(from, answer.server) || from_port != DNS_PORT || length < sizeof(struct dns_header) ||
        length > sizeof(answer.data) || answer.arrived) {
        return false;
    }
    const struct dns_header *h = (const struct dns_header *)data;
    if (ntohs(h->id) != answer.id) return false;     /* an answer to some other question */
    memcpy(answer.data, data, length);
    answer.length = length;
    __atomic_store_n(&answer.arrived, true, __ATOMIC_RELEASE);
    return false;
}

/* Write `name` as DNS labels: "github.com" becomes 6 g i t h u b 3 c o m 0.
   Returns the bytes written, or 0 if the name is not valid. */
static size_t put_name(uint8_t *out, const char *name) {
    size_t length = strlen(name), written = 0;
    if (length == 0 || length > 253) return 0;
    const char *part = name;
    while (*part != '\0') {
        const char *dot = part;
        while (*dot != '.' && *dot != '\0') dot++;
        size_t size = (size_t)(dot - part);
        if (size == 0 || size > 63) return 0;   /* empty label, or too long */
        out[written++] = (uint8_t)size;
        memcpy(out + written, part, size);
        written += size;
        part = *dot == '.' ? dot + 1 : dot;
    }
    out[written++] = 0;                         /* the empty label ends the name */
    return written;
}

/* Step over a name in a message: labels, or a 2-byte pointer to a name
   elsewhere (top two bits set), which answers use to avoid repeating it.
   Returns the offset after it, or 0 if it runs off the end. */
static size_t skip_name(const uint8_t *m, size_t length, size_t at) {
    while (at < length) {
        uint8_t size = m[at];
        if (size == 0) return at + 1;
        if ((size & 0xC0) == 0xC0) return at + 2 <= length ? at + 2 : 0;
        if (size & 0xC0) return 0;                  /* 0x40 and 0x80 are reserved */
        at += 1 + size;
    }
    return 0;
}

/* Copy the name at `at` to `out` (at most 256 bytes) as plain labels,
   following pointers. A pointer can point anywhere, even at itself, so
   only 16 jumps are allowed. Returns false if the name is damaged. */
static bool read_name(const uint8_t *m, size_t length, size_t at, uint8_t *out) {
    size_t written = 0;
    int jumps = 0;
    while (at < length) {
        uint8_t size = m[at];
        if ((size & 0xC0) == 0xC0) {
            if (at + 2 > length || ++jumps > 16) return false;
            at = (size_t)(size & 0x3F) << 8 | m[at + 1];
            continue;
        }
        if (size & 0xC0) return false;
        if (at + 1 + size > length || written + 1 + size > 256) return false;
        memcpy(out + written, m + at, 1 + (size_t)size);
        written += 1 + (size_t)size;
        if (size == 0) return true;
        at += 1 + size;
    }
    return false;
}

/* Are two names in label form the same? DNS ignores the case of letters. */
static bool same_name(const uint8_t *a, const uint8_t *b) {
    for (size_t i = 0;; ) {
        if (a[i] != b[i]) return false;             /* label sizes differ */
        size_t size = a[i++];
        if (size == 0) return true;
        for (; size > 0; size--, i++) {
            uint8_t x = a[i], y = b[i];
            if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
            if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
            if (x != y) return false;
        }
    }
}

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* Check that the answer is for `question` (the name we sent, as labels),
   then find its IPv4 address, following CNAMEs. */
static bool read_answer(const uint8_t *question, uint16_t want, struct net_addr *out) {
    const uint8_t *m = answer.data;
    size_t length = answer.length;
    const struct dns_header *h = (const struct dns_header *)m;
    uint16_t flags = ntohs(h->flags);
    if (!(flags & FLAG_RESPONSE) || ((flags >> 11) & 0xF) != 0) {
        last_error = "not an answer to a query";
        return false;
    }
    if (flags & FLAG_TRUNCATED) {
        last_error = "the answer was too long for UDP";
        return false;
    }
    if ((flags & 0xF) == 3) {
        last_error = "no such name";
        return false;
    }
    if ((flags & 0xF) != 0) {
        last_error = "the server could not answer";
        return false;
    }
    /* Our question, repeated: it must be exactly the one we asked. */
    uint8_t wanted[256];
    size_t at = sizeof(struct dns_header);
    if (ntohs(h->questions) != 1 || !read_name(m, length, at, wanted) ||
        (at = skip_name(m, length, at)) == 0 || at + 4 > length ||
        !same_name(wanted, question) || get16(m + at) != TYPE_A || get16(m + at + 2) != CLASS_IN) {
        last_error = "the answer is not for our question";
        return false;
    }
    at += 4;                                            /* type and class */
    for (int i = 0; i < ntohs(h->answers); i++) {
        uint8_t owner[256];
        if (!read_name(m, length, at, owner)) break;
        at = skip_name(m, length, at);
        if (at == 0 || at + 10 > length) break;
        uint16_t type = get16(m + at), class = get16(m + at + 2);
        uint16_t size = get16(m + at + 8);              /* after a 4-byte TTL */
        at += 10;
        if (at + size > length) break;
        /* Only records about the name we want count. A CNAME says "that
           name is another name for this one": from then on we want the
           other name, whose A record the server adds after it. */
        if (class == CLASS_IN && same_name(owner, wanted)) {
            const uint8_t *a = m + at;
            if (type == TYPE_A && want == TYPE_A && size == 4) {
                *out = addr_v4(IP(a[0], a[1], a[2], a[3]));
                return true;
            }
            if (type == TYPE_AAAA && want == TYPE_AAAA && size == 16) {
                memcpy(out->bytes, a, 16);
                return true;
            }
            if (type == TYPE_CNAME && !read_name(m, length, at, wanted)) break;
        }
        at += size;
    }
    last_error = "no address for that name";
    return false;
}

/* The server to ask: DHCP's, or else the one that the IPv6 router named. */
static bool server_address(struct net_addr *out) {
    struct ipv6_config v6;
    if (net.dns != 0) {
        *out = addr_v4(net.dns);
        return true;
    }
    ipv6_get_config(&v6);
    *out = v6.dns;
    return !addr_is_zero(v6.dns);
}

/* One question, about one type of address. *answered: there was an answer,
   if not a good one. */
static bool ask(const char *name, uint16_t want, struct net_addr *out, bool *answered) {
    uint8_t m[sizeof(struct dns_header) + 256 + 4] __attribute__((aligned(4)));
    struct dns_header *h = (struct dns_header *)m;
    size_t name_length = put_name(m + sizeof(*h), name);
    *answered = false;
    if (name_length == 0) {
        last_error = "not a valid name";
        return false;
    }
    last_error = "no answer";
    uint16_t port = udp_bind_any(got_answer, NULL);
    if (port == 0) return false;
    uint8_t *q = m + sizeof(*h) + name_length;
    q[0] = 0; q[1] = (uint8_t)want;
    q[2] = 0; q[3] = CLASS_IN;
    bool found = false;
    for (int attempt = 0; attempt < 2 && !*answered; attempt++) {
        answer.id = (uint16_t)random_u64();         /* random, so it is hard to fake */
        __atomic_store_n(&answer.arrived, false, __ATOMIC_RELEASE);
        h->id = htons(answer.id);
        h->flags = htons(FLAG_RECURSION_DESIRED);
        h->questions = htons(1);
        h->answers = h->authorities = h->additionals = 0;
        struct packet *p = udp_packet(m, sizeof(*h) + name_length + 4);
        if (p == NULL || !udp_send(answer.server, port, DNS_PORT, p)) break;
        uint64_t give_up = timer_ticks() + 200;     /* 2 seconds */
        while (timer_ticks() < give_up && !__atomic_load_n(&answer.arrived, __ATOMIC_ACQUIRE)) {
            thread_sleep(10);
        }
        if (answer.arrived) {
            *answered = true;
            found = read_answer(m + sizeof(*h), want, out);
        }
    }
    udp_unbind(port);
    return found;
}

bool dns_lookup(const char *name, struct net_addr *out) {
    if (strcmp(name, "localhost") == 0) {           /* never asked for outside (RFC 6761) */
        *out = addr_v4(IP(127, 0, 0, 1));
        return true;
    }
    bool found = false, answered;
    mutex_lock(&lookup_lock);
    if (!server_address(&answer.server)) {
        last_error = "no DNS server (DHCP did not give one)";
    } else {
        found = ask(name, TYPE_A, out, &answered);
        if (!found && answered) {
            const char *error = last_error;         /* about the name: more use than the second one */
            found = ask(name, TYPE_AAAA, out, &answered);
            if (!found) last_error = error;
        }
    }
    mutex_unlock(&lookup_lock);
    return found;
}

bool dns_save_config(void) {
    struct net_addr server;
    if (!server_address(&server)) return false;
    char line[16 + INET_TEXT] = "nameserver ";
    addr_text(server, line + strlen(line));
    memcpy(line + strlen(line), "\n", 2);
    struct vfs_node node;
    if (!vfs_find("/etc", &node) && !vfs_create("/etc", true, &node)) return false;
    bool ok = vfs_find("/etc/resolv.conf", &node) ? vfs_truncate(&node)
                                                  : vfs_create("/etc/resolv.conf", false, &node);
    return ok && vfs_write(&node, 0, line, strlen(line)) == (int64_t)strlen(line);
}
