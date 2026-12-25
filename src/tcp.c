#include "tcp.h"
#include "inos/errno.h"
#include "lock.h"
#include "poll.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "tcp_buffer.h"
#include "thread.h"
#include "tsc.h"

/* ---- Connections ---------------------------------------------------------------- */

enum tcp_state {
    TCP_FREE,                       /* slot not in use                          */
    TCP_SYN_SENT,                   /* we sent SYN (tcp_connect)                */
    TCP_SYN_RECEIVED,               /* they sent SYN, we answered SYN+ACK       */
    TCP_ESTABLISHED,                /* both ways open                           */
    TCP_CLOSE_WAIT,                 /* they sent FIN; we may still send         */
    TCP_FIN_WAIT_1,                 /* we sent FIN, not yet acknowledged        */
    TCP_FIN_WAIT_2,                 /* our FIN acknowledged; waiting for theirs */
    TCP_CLOSING,                    /* both sent FIN; ours not yet acknowledged */
    TCP_LAST_ACK,                   /* they closed, then we did; waiting for ack */
    TCP_TIME_WAIT,                  /* all done; catching late segments         */
    TCP_CLOSED,                     /* over; waits for tcp_close to free it     */
};

static const char *state_names[] = {
    "FREE", "SYN_SENT", "SYN_RECEIVED", "ESTABLISHED", "CLOSE_WAIT", "FIN_WAIT_1",
    "FIN_WAIT_2", "CLOSING", "LAST_ACK", "TIME_WAIT", "CLOSED",
};

#define MAX_CONNECTIONS 256
#define MAX_LISTENERS 16
#define BACKLOG 128                 /* connections to one port that nobody accepted yet */
#define HASH_SIZE 256
#define WINDOW_SHIFT 3              /* we count our window in units of 8 bytes */
#define RTO_INITIAL 1000000         /* microseconds: 1 s before the first measurement */
#define RTO_MIN 200000              /* Linux's minimum, 200 ms               */
#define RTO_MAX 60000000            /* 60 s                                  */
#define MAX_RETRIES 8               /* timeouts in a row before giving up    */
#define MAX_SYN_RETRIES 5
#define DELAYED_ACK 40000           /* acknowledge within 40 ms              */
#define TIME_WAIT_US 30000000       /* 30 s (twice the time a segment may live) */
#define BURST 16                    /* segments sent before others may have the lock */

/* Parts of a stream, from `from` up to but not including `to`, in order,
   with gaps between them: what arrived early, or what they say did. */
#define MAX_RANGES 16
struct ranges {
    struct { uint32_t from, to; } r[MAX_RANGES];
    int count;
};

struct tcp_listener {
    uint16_t port;                  /* 0: free                               */
    bool ending;                    /* tcp_unlisten is closing what it has   */
    int pending;                    /* its connections nobody accepted yet   */
    struct tcp_connection *first, *last;    /* those that are open: accept these */
    struct wait_queue waiters;
};

struct tcp_connection {
    struct lock lock;               /* guards all but what table_lock does   */
    /* Guarded by table_lock: */
    struct tcp_connection *next;    /* in its hash bucket, or the free list  */
    struct tcp_connection *accept_next;
    struct tcp_listener *listener;  /* it came to this one; NULL once accepted */
    bool owned;                     /* a thread holds it (accept or connect)  */
    bool listed;                    /* in its hash bucket: segments find it   */

    /* Fixed while it exists. */
    struct net_addr local, remote;
    uint16_t local_port, remote_port;

    enum tcp_state state;
    int error;                      /* why it broke: an errno, or 0          */
    bool peer_closed;               /* their FIN came: no more data          */
    bool closing;                   /* tcp_close was called: FIN after the data */
    bool abandoned;                 /* and nobody will read what comes       */
    bool fin_sent;                  /* our FIN is in flight                  */
    bool send_syn;                  /* send (again) our SYN or SYN+ACK       */
    bool ack_now;                   /* send an ACK without waiting           */
    bool probe;                     /* their window is 0: send one byte to ask */
    bool nodelay;
    bool more;                      /* the writer has more, right now: hold back a small segment */
    struct wait_queue waiters;      /* threads in read, write or connect     */

    /* What both sides can do, agreed on in the SYNs. */
    bool sack, timestamps;
    uint8_t send_shift, receive_shift;      /* window scaling */
    uint32_t mss;                   /* the most data in one segment          */

    /* Sending. Bytes before snd_una are acknowledged; snd_una up to snd_nxt
       are in flight; the rest of the send buffer is not sent yet. snd_max
       is the furthest we have ever sent. */
    uint32_t iss, snd_una, snd_nxt, snd_max, fin_seq;
    struct tcp_buffer out;          /* starts with byte snd_una              */
    uint32_t peer_window;           /* how much they will take               */
    uint32_t snd_wl1, snd_wl2;      /* seq and ack of the segment it came in */
    uint32_t cwnd, ssthresh;        /* congestion window, slow-start threshold */
    bool cwnd_limited;              /* there was more to send than cwnd let us */
    int dupacks;                    /* the same ACK again: a segment is missing */
    struct ranges sacked;           /* above snd_una, what they have already */
    bool recovering;                /* resending what was lost, until ...    */
    uint32_t recover;               /* ... everything before this is acknowledged */
    uint32_t resent;                /* what was lost before this is sent again */
    bool resend_now;                /* one segment, whatever cwnd says       */

    /* Timers and the round trip, in microseconds. */
    uint64_t retransmit_at;         /* 0: no timer                           */
    uint64_t ack_due;               /* 0: no ACK owed                        */
    uint64_t time_wait_until;
    uint64_t last_sent;
    uint32_t rto, srtt, rttvar;     /* RFC 6298                              */
    bool timing;                    /* measuring the bytes that end at rtt_seq */
    uint32_t rtt_seq;
    uint64_t rtt_start;
    int retries;
    uint32_t clock_offset;          /* our timestamps start anywhere         */
    uint32_t ts_recent;             /* their latest, which we send back      */

    /* Receiving: rcv_nxt is the next byte we expect. `in` holds what is
       ready to read, and after it, in place, what arrived early. */
    uint32_t irs, rcv_nxt;
    struct tcp_buffer in;
    struct ranges early;
    uint32_t early_latest;          /* where the last early segment began    */
    uint32_t last_ack;              /* the last ACK we sent                  */
    uint32_t window_end;            /* they may send up to here: never goes back */

    uint64_t bytes_sent, bytes_received, segments_resent;
};

/* The table: which connections there are. table_lock is taken after a
   connection's own lock, never before: whoever finds a connection here
   lets go of the table, locks the connection, and checks that it is still
   the same one (slots are used again, but always for connections). */
static struct lock table_lock;
LOCK_STATS(tcp, &table_lock, "tcp table");
static struct tcp_connection connections[MAX_CONNECTIONS];
static struct tcp_connection *buckets[HASH_SIZE];
static struct tcp_connection *free_list;
static int never_used;              /* connections from here on were never in use */
static int active;                  /* connections there are */
static struct tcp_listener listeners[MAX_LISTENERS];
static uint64_t timeouts, fast_retransmits, out_of_order, resent, refused;

static void count(uint64_t *counter) { __atomic_add_fetch(counter, 1, __ATOMIC_RELAXED); }

/* Sequence numbers wrap around at 2^32, so compare them by difference. */
static bool seq_before(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static bool seq_after(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static uint32_t seq_max(uint32_t a, uint32_t b) { return seq_after(a, b) ? a : b; }
static uint32_t seq_min(uint32_t a, uint32_t b) { return seq_before(a, b) ? a : b; }
static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t max32(uint32_t a, uint32_t b) { return a > b ? a : b; }

/* Microseconds from the time-stamp counter. A 10 ms timer tick is far too
   coarse for round trips. */
static uint64_t now_us(void) {
    uint64_t t = tsc_now();
    if (tsc_per_ms == 0) return 0;
    return t / tsc_per_ms * 1000 + t % tsc_per_ms * 1000 / tsc_per_ms;
}

static uint32_t timestamp(const struct tcp_connection *c) {
    return (uint32_t)(now_us() / 1000) + c->clock_offset;
}

/* ---- Ranges ------------------------------------------------------------------------ */

/* Add a part, joining it with those it touches. False if there are too
   many: it is not remembered. */
static bool ranges_add(struct ranges *s, uint32_t from, uint32_t to) {
    int first = 0;
    while (first < s->count && seq_before(s->r[first].to, from)) first++;
    int end = first;                /* the parts from first to end - 1 touch it */
    while (end < s->count && !seq_after(s->r[end].from, to)) {
        from = seq_min(from, s->r[end].from);
        to = seq_max(to, s->r[end].to);
        end++;
    }
    if (end == first && s->count == MAX_RANGES) return false;
    memmove(&s->r[first + 1], &s->r[end], (size_t)(s->count - end) * sizeof(s->r[0]));
    s->count += 1 - (end - first);
    s->r[first].from = from;
    s->r[first].to = to;
    return true;
}

/* Forget everything before `seq`. */
static void ranges_trim(struct ranges *s, uint32_t seq) {
    int gone = 0;
    while (gone < s->count && !seq_after(s->r[gone].to, seq)) gone++;
    s->count -= gone;
    memmove(&s->r[0], &s->r[gone], (size_t)s->count * sizeof(s->r[0]));
    if (s->count > 0) s->r[0].from = seq_max(s->r[0].from, seq);
}

/* How many of the bytes from `from` to `to` are in there. */
static uint32_t ranges_bytes(const struct ranges *s, uint32_t from, uint32_t to) {
    uint32_t bytes = 0;
    for (int i = 0; i < s->count; i++) {
        uint32_t a = seq_max(s->r[i].from, from), b = seq_min(s->r[i].to, to);
        if (seq_before(a, b)) bytes += b - a;
    }
    return bytes;
}

/* The first byte at or after `seq` that is not in there, and in *end where
   the next part begins (or `limit`). */
static uint32_t ranges_gap(const struct ranges *s, uint32_t seq, uint32_t limit, uint32_t *end) {
    *end = limit;
    for (int i = 0; i < s->count; i++) {
        if (seq_before(seq, s->r[i].from)) {
            *end = seq_min(limit, s->r[i].from);
            break;
        }
        if (seq_before(seq, s->r[i].to)) seq = s->r[i].to;
    }
    return seq;
}

/* ---- The table ------------------------------------------------------------------------ */

static struct tcp_connection **bucket_of(struct net_addr local, struct net_addr remote,
                                         uint16_t local_port, uint16_t remote_port) {
    uint32_t h = remote.words[3] ^ remote.words[2] ^ local.words[3] ^ ((uint32_t)remote_port << 16 | local_port);
    h *= 0x9E3779B1u;
    return &buckets[h >> 24];
}

static bool is_same(const struct tcp_connection *c, struct net_addr local, struct net_addr remote,
                    uint16_t local_port, uint16_t remote_port) {
    return c->local_port == local_port && c->remote_port == remote_port &&
           addr_equal(c->remote, remote) && addr_equal(c->local, local);
}

/* With table_lock held. */
static struct tcp_connection *lookup(struct net_addr local, struct net_addr remote,
                                     uint16_t local_port, uint16_t remote_port) {
    struct tcp_connection *c = *bucket_of(local, remote, local_port, remote_port);
    while (c != NULL && !is_same(c, local, remote, local_port, remote_port)) c = c->next;
    return c;
}

/* The connection with these ends, locked, or NULL. */
static struct tcp_connection *find(struct net_addr local, struct net_addr remote,
                                   uint16_t local_port, uint16_t remote_port) {
    lock_acquire(&table_lock);
    struct tcp_connection *c = lookup(local, remote, local_port, remote_port);
    lock_release(&table_lock);
    if (c == NULL) return NULL;
    lock_acquire(&c->lock);
    if (c->state != TCP_FREE && is_same(c, local, remote, local_port, remote_port)) return c;
    lock_release(&c->lock);                     /* it ended just now */
    return NULL;
}

/* With table_lock held: the listener for `port`, or NULL. */
static struct tcp_listener *find_listener(uint16_t port) {
    for (int i = 0; i < MAX_LISTENERS && port != 0; i++) {
        if (listeners[i].port == port && !listeners[i].ending) return &listeners[i];
    }
    return NULL;
}

/* With table_lock held: `c` does not wait to be accepted any more. */
static void leave_listener(struct tcp_connection *c) {
    struct tcp_listener *l = c->listener;
    if (l == NULL) return;
    struct tcp_connection *before = NULL;
    for (struct tcp_connection *q = l->first; q != NULL; before = q, q = q->accept_next) {
        if (q != c) continue;
        if (before != NULL) before->accept_next = c->accept_next;
        else l->first = c->accept_next;
        if (l->last == c) l->last = before;
        break;
    }
    l->pending--;
    c->listener = NULL;
}

/* With table_lock held: no segment finds `c` any more. */
static void unlist(struct tcp_connection *c) {
    if (!c->listed) return;
    struct tcp_connection **link = bucket_of(c->local, c->remote, c->local_port, c->remote_port);
    while (*link != c) link = &(*link)->next;
    *link = c->next;
    c->listed = false;
}

/* With c's lock held: when nothing more can happen on a connection that no
   thread holds, free it. */
static void maybe_free(struct tcp_connection *c, bool now) {
    if (c->state == TCP_FREE || (!now && c->state != TCP_CLOSED)) return;
    lock_acquire(&table_lock);
    if (c->owned) {                             /* perhaps accepted just now */
        lock_release(&table_lock);
        return;
    }
    leave_listener(c);
    unlist(c);
    tcp_buffer_free(&c->in);
    tcp_buffer_free(&c->out);
    c->state = TCP_FREE;
    c->next = free_list;
    free_list = c;
    active--;
    lock_release(&table_lock);
}

static struct tcp_connection *take_free(void) {
    lock_acquire(&table_lock);
    struct tcp_connection *c = free_list;
    if (c != NULL) free_list = c->next;
    else if (never_used < MAX_CONNECTIONS) c = &connections[never_used++];
    lock_release(&table_lock);
    return c;
}

/* A free slot. If there is none, the TIME_WAIT connection closest to its
   end: losing its last seconds is better than refusing a new one. */
static struct tcp_connection *new_connection(void) {
    struct tcp_connection *c;
    for (int tries = 0; (c = take_free()) == NULL && tries < 32; tries++) {
        struct tcp_connection *oldest = NULL;
        for (int i = 0; i < MAX_CONNECTIONS; i++) {     /* without locks: checked again below */
            struct tcp_connection *t = &connections[i];
            if (__atomic_load_n(&t->state, __ATOMIC_RELAXED) != TCP_TIME_WAIT || t->owned) continue;
            if (oldest == NULL || t->time_wait_until < oldest->time_wait_until) oldest = t;
        }
        if (oldest == NULL) return NULL;
        lock_acquire(&oldest->lock);
        if (oldest->state == TCP_TIME_WAIT) maybe_free(oldest, true);
        lock_release(&oldest->lock);
    }
    return c;
}

static uint64_t rotate(uint64_t x, int by) { return x << by | x >> (64 - by); }

static void sip_round(uint64_t v[4]) {
    v[0] += v[1]; v[1] = rotate(v[1], 13) ^ v[0]; v[0] = rotate(v[0], 32);
    v[2] += v[3]; v[3] = rotate(v[3], 16) ^ v[2];
    v[0] += v[3]; v[3] = rotate(v[3], 21) ^ v[0];
    v[2] += v[1]; v[1] = rotate(v[1], 17) ^ v[2]; v[2] = rotate(v[2], 32);
}

/* The first sequence number and the first timestamp of a connection
   (RFC 6528): a clock, plus a number that depends on the two ends and on a
   secret. Nobody else can guess it, but when the same two ports are used
   again soon, the new numbers come after the old ones. Then the other end,
   which still remembers the old connection, can tell the two apart.
   The hash is SipHash-2-4. With table_lock held. */
static void first_numbers(struct tcp_connection *c) {
    static uint64_t secret[2];
    if (secret[0] == 0) {
        secret[1] = random_u64();
        secret[0] = random_u64() | 1;
    }
    uint64_t words[5] = {
        c->local.halves[0], c->local.halves[1], c->remote.halves[0], c->remote.halves[1],
        (uint64_t)c->local_port << 16 | c->remote_port | 36ull << 56,
    };
    uint64_t v[4] = {
        secret[0] ^ 0x736f6d6570736575, secret[1] ^ 0x646f72616e646f6d,
        secret[0] ^ 0x6c7967656e657261, secret[1] ^ 0x7465646279746573,
    };
    for (int i = 0; i < 5; i++) {
        v[3] ^= words[i];
        sip_round(v);
        sip_round(v);
        v[0] ^= words[i];
    }
    v[2] ^= 0xFF;
    for (int i = 0; i < 4; i++) sip_round(v);
    uint64_t hash = v[0] ^ v[1] ^ v[2] ^ v[3];
    c->iss = (uint32_t)hash + (uint32_t)(now_us() / 4);
    c->clock_offset = (uint32_t)(hash >> 32);
    c->snd_una = c->recover = c->iss;
    c->snd_nxt = c->snd_max = c->iss + 1;       /* a SYN counts as one byte */
}

/* A new connection in the table, locked, with a hard to guess first sequence
   number. For one that they open, there must be a listener with room for
   it; for one that we open, local_port is 0 and it gets a free one. NULL
   if that fails. */
static struct tcp_connection *create(struct net_addr local, struct net_addr remote, uint16_t local_port,
                                     uint16_t remote_port) {
    struct tcp_connection *c = new_connection();
    if (c == NULL) return NULL;
    lock_acquire(&c->lock);
    size_t kept = __builtin_offsetof(struct tcp_connection, next);
    memset((uint8_t *)c + kept, 0, sizeof(*c) - kept);          /* all but the lock */
    c->local = local;
    c->remote = remote;
    c->remote_port = remote_port;
    c->mss = 536;                               /* until their SYN says otherwise */
    c->ssthresh = 0xFFFFFFFF;
    c->rto = RTO_INITIAL;
    c->receive_shift = WINDOW_SHIFT;
    c->sack = c->timestamps = true;             /* what we offer */
    c->send_syn = true;
    c->last_sent = now_us();
    c->retransmit_at = c->last_sent + c->rto;

    lock_acquire(&table_lock);
    bool ok = false;
    if (local_port != 0) {
        struct tcp_listener *l = find_listener(local_port);
        ok = l != NULL && l->pending < BACKLOG && lookup(local, remote, local_port, remote_port) == NULL;
        if (ok) {
            c->listener = l;
            l->pending++;
        }
        c->state = TCP_SYN_RECEIVED;
    } else {
        /* A random port that no connection to `remote` uses, so that nobody
           can guess it (RFC 6056). */
        for (int tries = 0; tries < 1000 && !ok; tries++) {
            local_port = (uint16_t)(49152 + random_u64() % 16384);
            ok = find_listener(local_port) == NULL && lookup(local, remote, local_port, remote_port) == NULL &&
                 !(local_port == remote_port && addr_equal(local, remote));
        }
        c->state = TCP_SYN_SENT;
        c->owned = true;
    }
    if (ok) {
        struct tcp_connection **bucket = bucket_of(local, remote, local_port, remote_port);
        c->local_port = local_port;
        first_numbers(c);
        c->next = *bucket;
        *bucket = c;
        c->listed = true;
        if (active++ == 0) net_clock_wake();
    } else {
        c->state = TCP_FREE;
        c->owned = false;
        c->next = free_list;
        free_list = c;
    }
    lock_release(&table_lock);
    if (ok) return c;
    lock_release(&c->lock);
    return NULL;
}

/* With c's lock held: something happened that a thread may wait for. */
static void wake(struct tcp_connection *c) {
    wait_queue_wake_all(&c->waiters);
    poll_notify();
}

/* With c's lock held: it is over, because of `error`. */
static void break_connection(struct tcp_connection *c, int error) {
    if (c->error == 0) c->error = error;
    c->state = TCP_CLOSED;
    c->retransmit_at = c->ack_due = 0;
    c->ack_now = c->send_syn = false;
    wake(c);
    maybe_free(c, false);
}

/* ---- Options -------------------------------------------------------------------------- */

#define OPTION_END        0
#define OPTION_NOTHING    1         /* padding */
#define OPTION_MSS        2
#define OPTION_WINDOW     3         /* window scaling: how far to shift */
#define OPTION_SACK_OK    4
#define OPTION_SACK       5
#define OPTION_TIMESTAMPS 8

struct options {
    uint32_t mss;                   /* 0: not given */
    int window_shift;               /* -1: not given */
    bool sack_ok, timestamps;
    uint32_t ts_value, ts_echo;
    const uint8_t *sack;            /* pairs of sequence numbers */
    int sack_count;
};

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint8_t *put32(uint8_t *p, uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) *p++ = (uint8_t)(value >> shift);
    return p;
}

static void read_options(const uint8_t *p, size_t length, struct options *o) {
    memset(o, 0, sizeof(*o));
    o->window_shift = -1;
    for (size_t i = 0; i < length && p[i] != OPTION_END; ) {
        if (p[i] == OPTION_NOTHING) { i++; continue; }
        if (i + 1 >= length || p[i + 1] < 2 || i + p[i + 1] > length) break;    /* damaged */
        uint8_t kind = p[i], size = p[i + 1];
        const uint8_t *value = p + i + 2;
        if (kind == OPTION_MSS && size == 4) o->mss = (uint32_t)(value[0] << 8 | value[1]);
        if (kind == OPTION_WINDOW && size == 3) o->window_shift = value[0] > 14 ? 14 : value[0];
        if (kind == OPTION_SACK_OK && size == 2) o->sack_ok = true;
        if (kind == OPTION_TIMESTAMPS && size == 10) {
            o->timestamps = true;
            o->ts_value = get32(value);
            o->ts_echo = get32(value + 4);
        }
        if (kind == OPTION_SACK && (size - 2) % 8 == 0) {
            o->sack = value;
            o->sack_count = (size - 2) / 8;
        }
        i += size;
    }
}

static uint8_t *put_timestamps(const struct tcp_connection *c, uint8_t *p) {
    *p++ = OPTION_TIMESTAMPS;
    *p++ = 10;
    p = put32(p, timestamp(c));
    return put32(p, c->ts_recent);
}

/* The options of our SYN, or of our SYN+ACK: only what they offered too. */
static size_t syn_options(const struct tcp_connection *c, uint8_t *out) {
    uint8_t *p = out;
    uint32_t mss = net_segment_size(c->remote);
    *p++ = OPTION_MSS;
    *p++ = 4;
    *p++ = (uint8_t)(mss >> 8);
    *p++ = (uint8_t)mss;
    if (c->sack) {
        *p++ = OPTION_SACK_OK;
        *p++ = 2;
    } else {
        *p++ = OPTION_NOTHING;
        *p++ = OPTION_NOTHING;
    }
    if (c->timestamps) {
        p = put_timestamps(c, p);
    } else {
        *p++ = OPTION_NOTHING;
        *p++ = OPTION_NOTHING;
    }
    if (c->receive_shift != 0) {
        *p++ = OPTION_NOTHING;
        *p++ = OPTION_WINDOW;
        *p++ = 3;
        *p++ = c->receive_shift;
    }
    return (size_t)(p - out);
}

/* How many of the parts that arrived early fit in the options. */
static int sack_blocks(const struct tcp_connection *c) {
    int most = c->timestamps ? 3 : 4;
    return !c->sack ? 0 : c->early.count < most ? c->early.count : most;
}

static size_t options_size(const struct tcp_connection *c) {
    int blocks = sack_blocks(c);
    return (c->timestamps ? 12u : 0u) + (blocks ? 4u + 8u * (uint32_t)blocks : 0u);
}

/* The options of every other segment. */
static size_t put_options(const struct tcp_connection *c, uint8_t *out) {
    uint8_t *p = out;
    int blocks = sack_blocks(c), latest = 0;
    if (c->timestamps) {
        *p++ = OPTION_NOTHING;
        *p++ = OPTION_NOTHING;
        p = put_timestamps(c, p);
    }
    if (blocks == 0) return (size_t)(p - out);
    *p++ = OPTION_NOTHING;
    *p++ = OPTION_NOTHING;
    *p++ = OPTION_SACK;
    *p++ = (uint8_t)(2 + 8 * blocks);
    /* The part that grew last comes first (RFC 2018), then the others in
       order, so that each is told several times and a lost ACK is no loss. */
    for (int i = 0; i < c->early.count; i++) {
        if (!seq_after(c->early.r[i].from, c->early_latest)) latest = i;
    }
    p = put32(p, c->early.r[latest].from);
    p = put32(p, c->early.r[latest].to);
    for (int i = 0, n = 1; i < c->early.count && n < blocks; i++) {
        if (i == latest) continue;
        p = put32(p, c->early.r[i].from);
        p = put32(p, c->early.r[i].to);
        n++;
    }
    return (size_t)(p - out);
}

/* ---- Sending ------------------------------------------------------------------------ */

/* How much room to tell them about. The end of the window never moves
   back, and only moves on by a worthwhile step: telling about every few
   bytes would make them send tiny segments (RFC 9293, 3.8.6.2.2). */
static uint32_t window_of(const struct tcp_connection *c) {
    uint32_t room = TCP_BUFFER_MAX - c->in.count;
    uint32_t told = seq_after(c->window_end, c->rcv_nxt) ? c->window_end - c->rcv_nxt : 0;
    return room < told + min32(c->mss, TCP_BUFFER_MAX / 2) ? told : room;
}

/* Send one segment: `length` bytes of the send buffer from `seq` on. False
   if there is no memory for it: then nothing has changed. */
static bool transmit(struct tcp_connection *c, uint32_t seq, uint32_t length, uint8_t flags) {
    struct packet *p = packet_alloc();
    if (p == NULL) return false;
    if (length > 0) tcp_buffer_get(&c->out, seq - c->snd_una, packet_put(p, length), length);
    uint8_t options[40];
    size_t size = flags & TCP_SYN ? syn_options(c, options) : put_options(c, options);
    memcpy(packet_push(p, size), options, size);
    struct tcp_header *h = packet_push(p, TCP_HEADER);
    uint32_t window = window_of(c);
    /* The window in a SYN is never scaled. */
    window = flags & TCP_SYN ? min32(window, 65535) : min32(window >> c->receive_shift, 65535) << c->receive_shift;
    h->source_port = htons(c->local_port);
    h->destination_port = htons(c->remote_port);
    h->seq = htonl(seq);
    h->ack = htonl(flags & TCP_ACK ? c->rcv_nxt : 0);
    h->data_offset = (uint8_t)(((TCP_HEADER + size) / 4) << 4);
    h->flags = flags;
    h->window = htons((uint16_t)(flags & TCP_SYN ? window : window >> c->receive_shift));
    h->urgent = 0;
    if (flags & TCP_ACK) {
        c->last_ack = c->rcv_nxt;
        if (seq_after(c->rcv_nxt + window, c->window_end)) c->window_end = c->rcv_nxt + window;
        c->ack_due = 0;
        c->ack_now = false;
    }
    c->last_sent = now_us();
    c->bytes_sent += length;
    net_checksum(p, __builtin_offsetof(struct tcp_header, checksum),
                 net_pseudo_sum(c->local, c->remote, IP_PROTOCOL_TCP, p->length));
    net_send(c->local, c->remote, IP_PROTOCOL_TCP, p);
    return true;
}

/* An RST that belongs to no connection. */
static void send_reset(struct net_addr from, struct net_addr to, uint16_t from_port, uint16_t to_port,
                       uint32_t seq, uint32_t ack, uint8_t flags) {
    struct packet *p = packet_alloc();
    if (p == NULL) return;
    struct tcp_header *h = packet_put(p, TCP_HEADER);
    memset(h, 0, TCP_HEADER);
    h->source_port = htons(from_port);
    h->destination_port = htons(to_port);
    h->seq = htonl(seq);
    h->ack = htonl(ack);
    h->data_offset = (uint8_t)((TCP_HEADER / 4) << 4);
    h->flags = TCP_RST | flags;
    net_checksum(p, __builtin_offsetof(struct tcp_header, checksum),
                 net_pseudo_sum(from, to, IP_PROTOCOL_TCP, p->length));
    net_send(from, to, IP_PROTOCOL_TCP, p);
}

/* While recovering: everything before this that they do not have is lost.
   A segment is when three more after it have arrived; the first always. */
static uint32_t lost_edge(const struct tcp_connection *c) {
    uint32_t edge = c->snd_una + c->mss;
    if (c->sacked.count > 0) edge = seq_max(edge, c->sacked.r[c->sacked.count - 1].to - 3 * c->mss);
    return seq_min(edge, c->snd_nxt);
}

/* How many bytes are on their way now, as far as we can tell (RFC 6675's
   "pipe"): sent, not acknowledged, not known to have arrived, not lost. */
static uint32_t in_flight(const struct tcp_connection *c) {
    uint32_t bytes = c->snd_nxt - c->snd_una;
    if (c->sack) bytes -= ranges_bytes(&c->sacked, c->snd_una, c->snd_nxt);
    else bytes -= min32(bytes, (uint32_t)c->dupacks * c->mss);      /* each means that one arrived */
    if (c->recovering) {
        uint32_t from = seq_max(c->resent, c->snd_una), edge = lost_edge(c);
        if (seq_before(from, edge)) {
            uint32_t lost = edge - from - ranges_bytes(&c->sacked, from, edge);
            bytes -= min32(bytes, lost);
        }
    }
    return bytes;
}

static void start_timer(struct tcp_connection *c) {
    if (c->retransmit_at == 0) c->retransmit_at = now_us() + c->rto;
}

/* Send our FIN, which comes after the last byte. */
static bool send_fin(struct tcp_connection *c, uint32_t seq) {
    if (!transmit(c, seq, 0, TCP_FIN | TCP_ACK)) return false;
    c->fin_sent = true;
    c->fin_seq = seq;
    start_timer(c);
    return true;
}

/* Something was lost: send the first part of it that we have not sent
   again yet. */
static bool resend_lost(struct tcp_connection *c, uint32_t data_end, uint32_t mss) {
    uint32_t end, edge = lost_edge(c);
    uint32_t seq = ranges_gap(&c->sacked, seq_max(c->resent, c->snd_una), c->snd_nxt, &end);
    if (!seq_before(seq, edge)) return false;
    if (!c->resend_now && in_flight(c) + mss > c->cwnd) return false;
    c->timing = false;                          /* Karn: never time a resent segment */
    if (!seq_before(seq, data_end)) {           /* only our FIN is missing */
        if (!send_fin(c, seq)) return false;
        c->resent = seq + 1;
    } else {
        uint32_t length = min32(seq_min(end, data_end) - seq, mss);
        if (!transmit(c, seq, length, TCP_ACK)) return false;
        c->resent = seq + length;
    }
    c->resend_now = false;
    c->segments_resent++;
    count(&resent);
    return true;
}

/* New data, or after a timeout all of it again from snd_nxt on: as much as
   their window and our congestion window allow. */
static bool send_data(struct tcp_connection *c, uint32_t data_end, uint32_t mss) {
    if (seq_before(c->snd_nxt, c->snd_max) && c->sacked.count > 0) {
        uint32_t end;                           /* not what they have already */
        c->snd_nxt = ranges_gap(&c->sacked, c->snd_nxt, c->snd_max, &end);
        if (seq_before(end, c->snd_max) && seq_after(end, c->snd_nxt)) mss = min32(mss, end - c->snd_nxt);
        if (seq_after(c->snd_nxt, data_end)) c->fin_sent = true;
    }
    if (c->fin_sent || !seq_before(c->snd_nxt, data_end)) return false;
    uint32_t unsent = data_end - c->snd_nxt, flight = in_flight(c), sent = c->snd_nxt - c->snd_una;
    uint32_t window = c->peer_window;
    if (window == 0 && c->probe && sent == 0) window = 1;       /* a window probe */
    /* After a pause we do not know what the network can take (RFC 5681, 4.1). */
    uint32_t initial = 10 * c->mss;
    if (sent == 0 && c->cwnd > initial && now_us() - c->last_sent > c->rto) c->cwnd = initial;
    uint32_t room = min32(window > sent ? window - sent : 0, c->cwnd > flight ? c->cwnd - flight : 0);
    uint32_t length = min32(min32(unsent, room), mss);
    c->cwnd_limited = c->cwnd < flight + min32(unsent, mss);
    /* Room for only part of a segment: wait for more, unless nothing is on
       its way that could bring it. */
    if (length < mss && length < unsent && sent > 0) return false;
    /* Nagle: while data is in flight, hold back a small segment until it is
       acknowledged or a full one has collected. Closing sends everything. */
    if (length < mss && length == unsent && !c->closing && c->snd_nxt == c->snd_max &&
        (c->more || (sent > 0 && !c->nodelay))) {
        return false;
    }
    if (length == 0) return false;
    if (!transmit(c, c->snd_nxt, length, TCP_ACK | (length == unsent ? TCP_PSH : 0))) return false;
    c->probe = false;
    if (seq_before(c->snd_nxt, c->snd_max)) {
        c->segments_resent++;
        count(&resent);
    } else if (!c->timing) {                    /* new bytes: time them if nothing else is timed */
        c->timing = true;
        c->rtt_seq = c->snd_nxt + length;
        c->rtt_start = now_us();
    }
    c->snd_nxt += length;
    c->snd_max = seq_max(c->snd_max, c->snd_nxt);
    start_timer(c);
    return true;
}

/* With c's lock held: send the next segment it should send, if any. */
static bool send_next(struct tcp_connection *c) {
    if (c->state == TCP_FREE || c->state == TCP_CLOSED) return false;
    if (c->send_syn) {
        if (!transmit(c, c->iss, 0, c->state == TCP_SYN_SENT ? TCP_SYN : TCP_SYN | TCP_ACK)) return false;
        c->send_syn = false;
        return true;
    }
    if (c->state == TCP_SYN_SENT || c->state == TCP_SYN_RECEIVED) return false;
    uint32_t data_end = c->snd_una + c->out.count;      /* after the last byte written */
    uint32_t mss = c->mss - (uint32_t)(options_size(c) - (c->timestamps ? 12 : 0));
    if (c->recovering && resend_lost(c, data_end, mss)) return true;
    if (send_data(c, data_end, mss)) return true;
    /* Our FIN, once every byte written has been sent. */
    if (c->closing && !c->fin_sent && c->snd_nxt == data_end) {
        if (!send_fin(c, c->snd_nxt)) return false;
        c->snd_nxt++;                           /* a FIN counts as one byte too */
        c->snd_max = seq_max(c->snd_max, c->snd_nxt);
        return true;
    }
    /* Nothing to send, but an acknowledgement is owed. */
    if (c->ack_now || (c->ack_due != 0 && now_us() >= c->ack_due)) transmit(c, c->snd_nxt, 0, TCP_ACK);
    return false;
}

/* With c's lock held: send whatever it has ready. Lets go of the lock
   now and then, for interrupts are off while we have it. */
static void output(struct tcp_connection *c) {
    for (int sent = 1; send_next(c); sent++) {
        if (sent % BURST == 0) {
            lock_release(&c->lock);
            lock_acquire(&c->lock);
        }
    }
}

/* ---- Receiving (on a net thread) ------------------------------------------------- */

/* A new round-trip measurement, in microseconds (RFC 6298). */
static void rtt_sample(struct tcp_connection *c, uint32_t rtt) {
    if (rtt == 0) rtt = 1;
    if (c->srtt == 0) {
        c->srtt = rtt;
        c->rttvar = rtt / 2;
    } else {
        uint32_t difference = c->srtt > rtt ? c->srtt - rtt : rtt - c->srtt;
        c->rttvar = (3 * c->rttvar + difference) / 4;       /* 3/4 old + 1/4 new */
        c->srtt = (7 * c->srtt + rtt) / 8;                  /* 7/8 old + 1/8 new */
    }
    c->rto = min32(max32(c->srtt + 4 * c->rttvar, RTO_MIN), RTO_MAX);
}

/* Their SYN: where their bytes start, and what they can do. */
static void take_syn(struct tcp_connection *c, const struct tcp_header *h, const struct options *o) {
    c->irs = ntohl(h->seq);
    c->rcv_nxt = c->window_end = c->last_ack = c->irs + 1;
    c->peer_window = ntohs(h->window);          /* never scaled in a SYN */
    c->snd_wl1 = c->irs;
    c->snd_wl2 = c->iss;
    c->mss = min32(max32(o->mss ? o->mss : 536, 64), net_segment_size(c->remote));
    c->sack = o->sack_ok;
    c->timestamps = o->timestamps;
    if (c->timestamps) {
        c->ts_recent = o->ts_value;
        c->mss -= 12;                           /* they come out of every segment */
    }
    if (o->window_shift >= 0) c->send_shift = (uint8_t)o->window_shift;
    else c->receive_shift = 0;                  /* both must do it, or neither */
    c->cwnd = 10 * c->mss;                      /* RFC 6928's first window */
}

/* Does any of a segment of `length` (data, plus 1 for a FIN) starting at
   `seq` fall inside the room we have from rcv_nxt? Sequence numbers wrap,
   so this uses seq_before/seq_after, never < and >. */
static bool acceptable(const struct tcp_connection *c, uint32_t seq, uint32_t length) {
    uint32_t room = TCP_BUFFER_MAX - c->in.count;
    uint32_t window_end = c->rcv_nxt + room;            /* one past the last byte */
    if (length == 0) {
        if (room == 0) return seq == c->rcv_nxt;
        return !seq_before(seq, c->rcv_nxt) && seq_before(seq, window_end);
    }
    if (room == 0) return false;                        /* even a probe: answer, don't keep */
    uint32_t last = seq + length - 1;
    bool first_in = !seq_before(seq, c->rcv_nxt) && seq_before(seq, window_end);
    bool last_in = !seq_before(last, c->rcv_nxt) && seq_before(last, window_end);
    return first_in || last_in;
}

/* They acknowledged everything before `ack`. */
static void acknowledged(struct tcp_connection *c, uint32_t ack, const struct options *o) {
    uint32_t acked = ack - c->snd_una;
    uint32_t data = min32(acked, c->out.count);         /* the rest is our FIN */
    tcp_buffer_drop(&c->out, data);
    if (c->out.count == 0) tcp_buffer_trim(&c->out);
    c->snd_una = ack;
    if (seq_before(c->snd_nxt, ack)) c->snd_nxt = ack;
    ranges_trim(&c->sacked, ack);
    if (c->timing && !seq_before(ack, c->rtt_seq)) {
        c->timing = false;
        rtt_sample(c, (uint32_t)(now_us() - c->rtt_start));
    } else if (!c->timing && c->timestamps && o->timestamps && o->ts_echo != 0) {
        /* The timestamp tells which copy of a resent segment they answer,
           so this works when the clock above cannot. */
        uint32_t ms = timestamp(c) - o->ts_echo;
        if (ms < 60000) rtt_sample(c, ms * 1000);
    }
    c->retries = 0;
    if (c->recovering && !seq_before(ack, c->recover)) {
        c->recovering = false;                          /* all that was lost has arrived */
        c->cwnd = c->ssthresh;
        c->dupacks = 0;
    } else if (c->recovering) {
        /* There is another hole after the one we filled. */
        if (!c->sack) {
            c->resent = ack;
            c->resend_now = true;
            int arrived = (int)(acked / c->mss);
            c->dupacks = c->dupacks > arrived ? c->dupacks - arrived : 0;
        }
    } else {
        c->dupacks = 0;
        /* Slow start: up to two more segments for each ACK, doubling each
           round trip. Past ssthresh, congestion avoidance: about one more
           per round trip. Only if it is what holds us back. */
        if (c->cwnd_limited) {
            if (c->cwnd < c->ssthresh) c->cwnd += min32(acked, 2 * c->mss);
            else c->cwnd += max32((uint32_t)((uint64_t)c->mss * acked / c->cwnd), 1);
        }
        /* No more can ever be in flight than the send buffer holds. */
        c->cwnd = min32(c->cwnd, TCP_BUFFER_MAX);
    }
    c->retransmit_at = c->snd_una == c->snd_max ? 0 : now_us() + c->rto;
}

/* Which segments arrived after a gap (RFC 2018). */
static void take_sack(struct tcp_connection *c, const struct options *o) {
    for (int i = 0; i < o->sack_count; i++) {
        uint32_t from = get32(o->sack + 8 * i), to = get32(o->sack + 8 * i + 4);
        /* Only what makes sense: above what is acknowledged, and sent. */
        if (seq_before(from, to) && seq_after(to, c->snd_una) && !seq_after(to, c->snd_max)) {
            ranges_add(&c->sacked, seq_max(from, c->snd_una), to);
        }
    }
}

/* Three segments after a gap have arrived: what is missing is lost, not
   late. Send it again now, at half the speed. */
static void maybe_recover(struct tcp_connection *c) {
    if (c->recovering || seq_before(c->snd_una, c->recover) || c->snd_una == c->snd_nxt) return;
    bool lost = c->dupacks >= 3 ||
                (c->sacked.count > 0 && c->sacked.r[c->sacked.count - 1].to - c->snd_una > 3 * c->mss);
    if (!lost) return;
    c->ssthresh = max32((c->snd_nxt - c->snd_una) / 2, 2 * c->mss);
    c->cwnd = c->ssthresh;
    c->recovering = c->resend_now = true;
    c->recover = c->snd_max;
    c->resent = c->snd_una;
    count(&fast_retransmits);
}

/* Keep `length` bytes that start at sequence `seq`, if they fit in our
   window. Bytes in order become readable; early ones wait in place. */
static void store(struct tcp_connection *c, uint32_t seq, const uint8_t *data, uint32_t length) {
    if (seq_before(seq, c->rcv_nxt)) {                  /* some we already have */
        uint32_t skip = c->rcv_nxt - seq;
        if (skip >= length) return;
        seq += skip;
        data += skip;
        length -= skip;
    }
    uint32_t offset = seq - c->rcv_nxt;                 /* how far past the next byte */
    uint32_t room = TCP_BUFFER_MAX - c->in.count;
    if (offset >= room) return;
    length = min32(length, room - offset);
    length = (uint32_t)tcp_buffer_put(&c->in, c->in.count + offset, data, length);
    if (length == 0) return;                            /* no memory: they will send it again */
    if (offset > 0) {
        count(&out_of_order);
        if (ranges_add(&c->early, seq, seq + length)) c->early_latest = seq;
        return;
    }
    uint32_t end = seq + length;
    while (c->early.count > 0 && !seq_after(c->early.r[0].from, end)) {     /* the gap is filled */
        end = seq_max(end, c->early.r[0].to);
        ranges_trim(&c->early, end);
    }
    c->in.count += end - c->rcv_nxt;
    c->bytes_received += end - c->rcv_nxt;
    c->rcv_nxt = end;
}

/* The handshake of a connection that they opened is done: accept can have
   it. */
static void offer_to_accept(struct tcp_connection *c) {
    lock_acquire(&table_lock);
    struct tcp_listener *l = c->listener;
    if (l != NULL) {
        c->accept_next = NULL;
        if (l->first == NULL) l->first = c;
        else l->last->accept_next = c;
        l->last = c;
        wait_queue_wake_all(&l->waiters);
    }
    lock_release(&table_lock);
    poll_notify();
}

/* A segment for a port where no such connection is. */
static void receive_unknown(struct net_addr from, struct net_addr to, const struct tcp_header *h,
                            const struct options *o, uint32_t length) {
    uint16_t remote_port = ntohs(h->source_port), local_port = ntohs(h->destination_port);
    uint32_t seq = ntohl(h->seq);
    uint8_t flags = h->flags;
    if (flags & TCP_RST) return;
    if ((flags & (TCP_SYN | TCP_ACK)) == TCP_SYN) {
        lock_acquire(&table_lock);
        bool listening = find_listener(local_port) != NULL;
        lock_release(&table_lock);
        if (listening) {
            /* Someone wants to connect: remember them, answer SYN+ACK. With
               no room for them, say nothing: they will ask again. */
            struct tcp_connection *c = create(to, from, local_port, remote_port);
            if (c == NULL) {
                count(&refused);
                return;
            }
            take_syn(c, h, o);
            output(c);
            lock_release(&c->lock);
            return;
        }
    }
    /* Nobody here: say so with RST, as the standard asks. */
    if (flags & TCP_ACK) {
        send_reset(to, from, local_port, remote_port, ntohl(h->ack), 0, 0);
    } else {
        send_reset(to, from, local_port, remote_port, 0,
                   seq + length + ((flags & TCP_SYN) ? 1 : 0) + ((flags & TCP_FIN) ? 1 : 0), TCP_ACK);
    }
}

/* Waiting for SYN+ACK to our SYN. */
static void receive_syn_sent(struct tcp_connection *c, const struct tcp_header *h, const struct options *o) {
    uint32_t ack = ntohl(h->ack);
    bool our_ack = (h->flags & TCP_ACK) && ack == c->iss + 1;
    if (h->flags & TCP_RST) {
        if (our_ack) break_connection(c, ECONNREFUSED);
    } else if ((h->flags & TCP_ACK) && !our_ack) {      /* about a connection from before */
        send_reset(c->local, c->remote, c->local_port, c->remote_port, ack, 0, 0);
    } else if ((h->flags & TCP_SYN) && our_ack) {
        take_syn(c, h, o);
        c->snd_una = c->iss + 1;
        c->retransmit_at = 0;
        c->retries = 0;
        if (c->rtt_start != 0) rtt_sample(c, (uint32_t)(now_us() - c->rtt_start));
        c->state = TCP_ESTABLISHED;
        c->ack_now = true;                              /* the third part of the handshake */
        wake(c);
    }
}

/* The ACK of a segment inside our window. False: there is no more to do
   with the segment. */
static bool receive_ack(struct tcp_connection *c, const struct tcp_header *h, const struct options *o,
                        uint32_t length) {
    uint32_t seq = ntohl(h->seq), ack = ntohl(h->ack);
    if (c->state == TCP_SYN_RECEIVED) {
        if (ack != c->iss + 1) {
            send_reset(c->local, c->remote, c->local_port, c->remote_port, ack, 0, 0);
            return false;
        }
        c->snd_una = c->iss + 1;
        c->retransmit_at = 0;
        c->retries = 0;
        c->state = TCP_ESTABLISHED;                     /* the handshake is done */
        offer_to_accept(c);
    }
    if (seq_after(ack, c->snd_max)) {
        c->ack_now = true;                              /* for bytes we never sent: ignore it */
        return false;
    }
    /* Take their window only from a segment newer than the one we last
       took it from, so a late, reordered segment cannot change it
       (RFC 9293's SND.WL1 and SND.WL2). */
    uint32_t old_window = c->peer_window;
    if (!seq_before(ack, c->snd_una) &&
        (seq_after(seq, c->snd_wl1) || (seq == c->snd_wl1 && !seq_before(ack, c->snd_wl2)))) {
        c->peer_window = (uint32_t)ntohs(h->window) << c->send_shift;
        c->snd_wl1 = seq;
        c->snd_wl2 = ack;
        if (c->peer_window == 0) c->retries = 0;        /* they are there, only busy */
        else if (old_window == 0 && c->snd_nxt != c->snd_una) c->snd_nxt = c->snd_una;    /* the probe did not count */
    }
    if (c->sack) take_sack(c, o);
    if (seq_after(ack, c->snd_una)) {
        acknowledged(c, ack, o);
        /* A writer waits until there is a good deal of room. */
        if (c->out.count <= TCP_BUFFER_MAX / 2) wake(c);
    } else if (ack == c->snd_una && length == 0 && !(h->flags & TCP_FIN) && c->snd_nxt != c->snd_una &&
               c->peer_window == old_window && c->peer_window != 0) {
        c->dupacks++;                                   /* they got something after a gap */
    }
    maybe_recover(c);
    if (c->fin_sent && seq_after(c->snd_una, c->fin_seq)) {     /* they have our FIN */
        if (c->state == TCP_FIN_WAIT_1) {
            c->state = TCP_FIN_WAIT_2;
            /* Don't wait for ever for their FIN (Linux: 60 s). */
            c->time_wait_until = now_us() + 2 * TIME_WAIT_US;
        } else if (c->state == TCP_CLOSING) {
            c->state = TCP_TIME_WAIT;
            c->time_wait_until = now_us() + TIME_WAIT_US;
        } else if (c->state == TCP_LAST_ACK) {
            c->state = TCP_CLOSED;
        }
    }
    return true;
}

/* The data of a segment inside our window, and their FIN. */
static void receive_data(struct tcp_connection *c, uint32_t seq, uint8_t flags, const uint8_t *data,
                         uint32_t length) {
    bool can_receive = c->state == TCP_ESTABLISHED || c->state == TCP_FIN_WAIT_1 ||
                       c->state == TCP_FIN_WAIT_2;
    if (length > 0 && can_receive && c->abandoned) {
        /* Our program has closed it and will never read this. Say so, or
           they would go on sending into nothing (RFC 9293, 3.6.1). */
        send_reset(c->local, c->remote, c->local_port, c->remote_port, c->snd_nxt, 0, 0);
        break_connection(c, ECONNRESET);
        return;
    }
    if (length > 0 && can_receive) {
        uint32_t before = c->rcv_nxt;
        store(c, seq, data, length);
        /* Acknowledge at once if this segment was not the next one in
           order (so they learn where we are), if it filled a gap, or if
           an ACK was already owed: every second segment. Otherwise wait up
           to 40 ms, in case our answer can carry the ACK. */
        if (seq != before || c->rcv_nxt != seq + length || c->ack_due != 0) c->ack_now = true;
        else c->ack_due = now_us() + DELAYED_ACK;
        if (c->rcv_nxt != before) wake(c);
    } else if (length > 0) {
        c->ack_now = true;
    }
    if (!(flags & TCP_FIN) || c->state == TCP_SYN_RECEIVED) return;
    c->ack_now = true;
    /* Their FIN counts if it comes right after the data we have. After a
       gap we do not keep it: they will send it again. */
    if (seq + length != c->rcv_nxt - (c->peer_closed ? 1 : 0)) return;
    if (!c->peer_closed) {
        c->rcv_nxt++;                                   /* a FIN counts as one byte too */
        c->peer_closed = true;
        if (c->state == TCP_ESTABLISHED) c->state = TCP_CLOSE_WAIT;
        else if (c->state == TCP_FIN_WAIT_1) c->state = TCP_CLOSING;
        else if (c->state == TCP_FIN_WAIT_2) c->state = TCP_TIME_WAIT;
        wake(c);
    }
    if (c->state == TCP_TIME_WAIT) c->time_wait_until = now_us() + TIME_WAIT_US;    /* also for a repeat */
}

/* With c's lock held. */
static void receive(struct tcp_connection *c, const struct tcp_header *h, const struct options *o,
                    const uint8_t *data, uint32_t length) {
    uint32_t seq = ntohl(h->seq);
    uint8_t flags = h->flags;
    if (c->state == TCP_CLOSED) return;
    if (c->state == TCP_SYN_SENT) {
        receive_syn_sent(c, h, o);
        return;
    }
    if (flags & TCP_RST) {
        /* Only believe an RST that fits where we are in their stream. */
        if (seq == c->rcv_nxt) break_connection(c, ECONNRESET);
        else if (acceptable(c, seq, 0)) c->ack_now = true;      /* RFC 5961: let them prove it */
        return;
    }
    if (flags & TCP_SYN) {
        /* Their SYN again: our SYN+ACK was lost. Send it again. */
        if (c->state == TCP_SYN_RECEIVED && seq == c->irs) c->send_syn = true;
        else c->ack_now = true;
        return;
    }
    /* An old segment that wandered about, from before the numbers wrapped
       around: its timestamp gives it away (RFC 7323, PAWS). */
    if (c->timestamps && o->timestamps && seq_before(o->ts_value, c->ts_recent)) {
        c->ack_now = true;
        return;
    }
    /* Is any of the segment inside our receive window (RFC 9293, 3.10.7.4)?
       If not, it is an old repeat or a forgery: say where we are with an
       ACK, and use nothing in it, not even its ACK number. */
    if (!acceptable(c, seq, length + ((flags & TCP_FIN) ? 1 : 0))) {
        if (c->state == TCP_TIME_WAIT && (flags & TCP_FIN)) {
            c->time_wait_until = now_us() + TIME_WAIT_US;       /* their FIN again */
        }
        c->ack_now = true;
        return;
    }
    if (c->timestamps && o->timestamps && !seq_after(seq, c->last_ack)) c->ts_recent = o->ts_value;
    if (!(flags & TCP_ACK) || !receive_ack(c, h, o, length)) return;
    receive_data(c, seq, flags, data, length);
    maybe_free(c, false);
}

void tcp_receive(struct net_addr from, struct net_addr to, struct packet *p) {
    if (p->length < TCP_HEADER) return;
    const struct tcp_header *h = (const struct tcp_header *)p->data;
    uint32_t header = (uint32_t)(h->data_offset >> 4) * 4;
    if (header < TCP_HEADER || header > p->length) return;
    if (!net_checksum_ok(p, net_pseudo_sum(from, to, IP_PROTOCOL_TCP, p->length))) return;     /* damaged */

    struct options o;
    read_options(p->data + TCP_HEADER, header - TCP_HEADER, &o);
    uint16_t remote_port = ntohs(h->source_port), local_port = ntohs(h->destination_port);
    struct tcp_connection *c = find(to, from, local_port, remote_port);
    if (c != NULL && c->state == TCP_TIME_WAIT && (h->flags & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN &&
        (seq_after(ntohl(h->seq), c->rcv_nxt) ||
         (c->timestamps && o.timestamps && seq_after(o.ts_value, c->ts_recent)))) {
        /* They use the same port again for a new connection: the old one
           has waited long enough (RFC 9293, 3.6.1, and RFC 6191). */
        c->state = TCP_CLOSED;
        lock_acquire(&table_lock);
        unlist(c);                      /* a thread may still hold it: then tcp_close frees it */
        lock_release(&table_lock);
        maybe_free(c, false);
        lock_release(&c->lock);
        c = NULL;
    }
    if (c == NULL) {
        receive_unknown(from, to, h, &o, p->length - header);
        return;
    }
    receive(c, h, &o, p->data + header, p->length - header);
    output(c);
    lock_release(&c->lock);
}

void tcp_path_mtu(struct net_addr local, struct net_addr remote, uint16_t local_port,
                  uint16_t remote_port, uint32_t mtu) {
    struct tcp_connection *c = find(local, remote, local_port, remote_port);
    if (c == NULL) return;
    uint32_t headers = 1500 - net_segment_size(remote) + (c->timestamps ? 12 : 0);
    uint32_t mss = max32(mtu, 576) - headers;
    if (mss < c->mss && c->snd_nxt != c->snd_una && c->state >= TCP_ESTABLISHED) {
        c->mss = mss;
        c->snd_nxt = c->snd_una;                /* what is on its way will not arrive */
        c->recovering = c->timing = false;
        c->fin_sent = false;
        output(c);
    }
    lock_release(&c->lock);
}

/* ---- Timers ------------------------------------------------------------------------- */

static void timeout(struct tcp_connection *c) {
    bool opening = c->state == TCP_SYN_SENT || c->state == TCP_SYN_RECEIVED;
    if (++c->retries > (opening ? MAX_SYN_RETRIES : MAX_RETRIES)) {
        break_connection(c, ETIMEDOUT);         /* they stopped answering */
        return;
    }
    c->rto = min32(c->rto * 2, RTO_MAX);        /* wait twice as long next time */
    c->retransmit_at = now_us() + c->rto;
    c->timing = false;
    if (opening) {
        c->send_syn = true;
        c->rtt_start = 0;
        return;
    }
    if (c->peer_window == 0 && c->snd_nxt - c->snd_una <= 1 && c->out.count > 0) {
        c->snd_nxt = c->snd_una;
        c->probe = true;                        /* not a loss: ask if they have room yet */
        return;
    }
    if (c->snd_max == c->snd_una) {             /* nothing in flight after all */
        c->retransmit_at = 0;
        return;
    }
    /* Something was lost: start again from the first unacknowledged byte,
       one segment at a time (RFC 5681). They may have forgotten what they
       told us with SACK (RFC 2018, 8), so we do too. */
    count(&timeouts);
    c->ssthresh = max32(in_flight(c) / 2, 2 * c->mss);
    c->cwnd = c->mss;
    c->snd_nxt = c->snd_una;
    c->sacked.count = 0;
    c->recovering = false;
    c->recover = c->snd_max;
    c->dupacks = 0;
    c->fin_sent = false;
}

bool tcp_tick(void) {
    if (__atomic_load_n(&active, __ATOMIC_RELAXED) == 0) return false;
    int used = __atomic_load_n(&never_used, __ATOMIC_ACQUIRE);
    for (int i = 0; i < used; i++) {
        struct tcp_connection *c = &connections[i];
        if (__atomic_load_n(&c->state, __ATOMIC_RELAXED) == TCP_FREE) continue;
        lock_acquire(&c->lock);
        uint64_t now = now_us();
        if (c->state == TCP_TIME_WAIT || (c->state == TCP_FIN_WAIT_2 && c->abandoned)) {
            if (now >= c->time_wait_until) {
                c->state = TCP_CLOSED;
                wake(c);
                maybe_free(c, false);
            }
        } else if (c->state != TCP_FREE && c->state != TCP_CLOSED) {
            if (c->retransmit_at != 0 && now >= c->retransmit_at) timeout(c);
            /* Data waiting while their window is 0: ask now and then. */
            if (c->peer_window == 0 && c->out.count > 0 && c->retransmit_at == 0) {
                c->retransmit_at = now + c->rto;
            }
        }
        output(c);
        lock_release(&c->lock);
    }
    return true;
}

/* ---- The calls a program makes (on its own thread) ----------------------------------- */

/* When a wait of `ms` ends, on the time-stamp counter; 0 for "no limit". */
static uint64_t deadline(uint64_t ms) {
    return ms == 0 ? 0 : tsc_now() + ns_to_tsc(ms * 1000000);
}

/* Wait on `q`, which `lock` guards, until it is woken; the lock is held
   before and after. 0, or -EINTR or -ETIMEDOUT. */
static int64_t wait_on(struct wait_queue *q, struct lock *lock, uint64_t until) {
    struct thread *me = thread_current();
    uint64_t now = tsc_now(), ns = 1000000000ull;       /* at least look every second */
    if (until != 0) {
        if (now >= until) return -ETIMEDOUT;
        uint64_t left = tsc_to_us(until - now) * 1000 + 1000;
        if (left < ns) ns = left;
    }
    wait_queue_add(q, me);
    me->interruptible = true;
    lock_release(lock);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);            /* pairs with thread_kill's check */
    if (!thread_interrupted()) thread_block_timeout(ns);
    me->interruptible = false;
    lock_acquire(lock);
    wait_queue_remove(q, me);
    return thread_interrupted() ? -EINTR : 0;
}

bool tcp_listen(uint16_t port) {
    bool ok = false;
    lock_acquire(&table_lock);
    bool taken = port == 0;
    for (int i = 0; i < MAX_LISTENERS; i++) taken |= listeners[i].port == port;
    for (int i = 0; i < MAX_LISTENERS && !taken && !ok; i++) {
        if (listeners[i].port != 0) continue;
        memset(&listeners[i], 0, sizeof(listeners[i]));
        listeners[i].port = port;
        ok = true;
    }
    lock_release(&table_lock);
    return ok;
}

void tcp_unlisten(uint16_t port) {
    lock_acquire(&table_lock);
    struct tcp_listener *l = find_listener(port);
    if (l != NULL) l->ending = true;            /* no new ones from now on */
    lock_release(&table_lock);
    if (l == NULL) return;
    /* Connections that arrived but were never accepted: nobody ever will
       now. Tell the other side. */
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        if (__atomic_load_n(&c->listener, __ATOMIC_RELAXED) != l) continue;
        lock_acquire(&c->lock);
        if (c->state != TCP_FREE && c->listener == l) {
            send_reset(c->local, c->remote, c->local_port, c->remote_port, c->snd_nxt, c->rcv_nxt, TCP_ACK);
            break_connection(c, ECONNRESET);    /* and leaves the listener */
        }
        lock_release(&c->lock);
    }
    lock_acquire(&table_lock);
    l->port = 0;
    lock_release(&table_lock);
}

int64_t tcp_accept(uint16_t port, bool nonblock, uint64_t ms, struct tcp_connection **out) {
    uint64_t until = deadline(ms);
    int64_t error = 0;
    lock_acquire(&table_lock);
    for (;;) {
        struct tcp_listener *l = find_listener(port);
        struct tcp_connection *c = l != NULL ? l->first : NULL;
        if (c != NULL) {
            leave_listener(c);
            c->owned = true;
            *out = c;
            break;
        }
        error = l == NULL ? -EINVAL : nonblock ? -EAGAIN : wait_on(&l->waiters, &table_lock, until);
        if (error) break;
    }
    lock_release(&table_lock);
    return error;
}

bool tcp_accept_ready(uint16_t port) {
    lock_acquire(&table_lock);
    struct tcp_listener *l = find_listener(port);
    bool ready = l != NULL && l->first != NULL;
    lock_release(&table_lock);
    return ready;
}

/* May the program still write? */
static bool can_write(const struct tcp_connection *c) {
    return (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT) && !c->closing;
}

void tcp_ready(struct tcp_connection *c, bool *readable, bool *writable, bool *broken) {
    lock_acquire(&c->lock);
    *readable = c->in.count > 0 || c->peer_closed || c->state == TCP_CLOSED;    /* as tcp_read */
    *writable = can_write(c) && c->out.count <= TCP_BUFFER_MAX / 2;
    *broken = c->error != 0;
    lock_release(&c->lock);
}

int64_t tcp_open(struct net_addr to, uint16_t port, struct tcp_connection **out) {
    struct net_addr from = net_source(to);
    if (addr_is_zero(from)) return -ENETUNREACH;
    if (port == 0 || net_is_broadcast(to)) return -EINVAL;
    struct tcp_connection *c = create(from, to, 0, port);
    if (c == NULL) return -ENOMEM;
    c->rtt_start = now_us();
    output(c);                                  /* the SYN */
    lock_release(&c->lock);
    *out = c;
    return 0;
}

/* With c's lock held. */
static int64_t status(const struct tcp_connection *c) {
    if (c->error != 0) return -c->error;
    return c->state == TCP_SYN_SENT ? -EINPROGRESS : 0;
}

int64_t tcp_status(struct tcp_connection *c) {
    lock_acquire(&c->lock);
    int64_t result = status(c);
    lock_release(&c->lock);
    return result;
}

int64_t tcp_wait_open(struct tcp_connection *c, uint64_t ms) {
    uint64_t until = deadline(ms);
    int64_t result;
    lock_acquire(&c->lock);
    while ((result = status(c)) == -EINPROGRESS) {
        int64_t error = wait_on(&c->waiters, &c->lock, until);
        if (error) {
            result = error;
            break;
        }
    }
    lock_release(&c->lock);
    return result;
}

struct tcp_connection *tcp_connect(struct net_addr to, uint16_t port, uint64_t ms) {
    struct tcp_connection *c;
    if (tcp_open(to, port, &c) != 0) return NULL;
    if (tcp_wait_open(c, ms) == 0) return c;
    tcp_close(c);                               /* gives the slot back */
    return NULL;
}

void tcp_peer(const struct tcp_connection *c, struct net_addr *ip, uint16_t *port) {
    *ip = c->remote;
    *port = c->remote_port;
}

void tcp_local(const struct tcp_connection *c, struct net_addr *ip, uint16_t *port) {
    *ip = c->local;
    *port = c->local_port;
}

int64_t tcp_read(struct tcp_connection *c, void *buffer, size_t size, bool nonblock, uint64_t ms) {
    uint64_t until = deadline(ms);
    int64_t result = 0;
    lock_acquire(&c->lock);
    while (c->in.count == 0 && size > 0) {
        if (c->error != 0) result = -c->error;
        else if (c->peer_closed || c->state == TCP_CLOSED) break;       /* the end */
        else result = nonblock ? -EAGAIN : wait_on(&c->waiters, &c->lock, until);
        if (result) {
            lock_release(&c->lock);
            return result;
        }
    }
    uint32_t n = (uint32_t)(c->in.count < size ? c->in.count : size);
    if (n > 0) {
        tcp_buffer_get(&c->in, 0, buffer, n);
        tcp_buffer_drop(&c->in, n);
        if (c->in.count == 0 && c->early.count == 0) tcp_buffer_trim(&c->in);
        /* If much more room is there than they know, tell them. */
        uint32_t told = seq_after(c->window_end, c->rcv_nxt) ? c->window_end - c->rcv_nxt : 0;
        uint32_t news = TCP_BUFFER_MAX - c->in.count - told;
        if (!c->peer_closed && (news >= TCP_BUFFER_MAX / 4 || (told < 2 * c->mss && news >= c->mss))) {
            c->ack_now = true;
            output(c);
        }
    }
    lock_release(&c->lock);
    return n;
}

int64_t tcp_write(struct tcp_connection *c, const void *data, size_t length, bool nonblock, bool more) {
    const uint8_t *bytes = data;
    size_t done = 0;
    int64_t error = 0;
    lock_acquire(&c->lock);
    c->more = more;
    if (length == 0) output(c);                 /* only to say that no more follows */
    while (done < length) {
        if (!can_write(c)) {
            error = c->error ? -c->error : c->state == TCP_SYN_SENT ? -ENOTCONN : -EPIPE;
            break;
        }
        /* Copy what fits into the send buffer; output sends it as their
           window and the congestion window allow. */
        size_t n = min32((uint32_t)(length - done < TCP_BUFFER_MAX ? length - done : TCP_BUFFER_MAX),
                         TCP_BUFFER_MAX - c->out.count);
        n = tcp_buffer_put(&c->out, c->out.count, bytes + done, n);
        c->out.count += (uint32_t)n;
        done += n;
        output(c);
        if (done == length) break;
        error = nonblock ? -EAGAIN : wait_on(&c->waiters, &c->lock, 0);     /* full: wait for ACKs */
        if (error) break;
    }
    if (done < length && more) {                /* no more follows after all */
        c->more = false;
        output(c);
    }
    lock_release(&c->lock);
    return done > 0 ? (int64_t)done : error;
}

void tcp_set_nodelay(struct tcp_connection *c, bool on) {
    lock_acquire(&c->lock);
    c->nodelay = on;
    output(c);
    lock_release(&c->lock);
}

/* With c's lock held: our FIN goes out after the data. */
static void finish(struct tcp_connection *c) {
    if (c->closing) return;
    c->closing = true;
    if (c->state == TCP_ESTABLISHED) c->state = TCP_FIN_WAIT_1;
    else if (c->state == TCP_CLOSE_WAIT) c->state = TCP_LAST_ACK;
    else if (c->state == TCP_SYN_RECEIVED || c->state == TCP_SYN_SENT) c->state = TCP_CLOSED;
}

int64_t tcp_shutdown(struct tcp_connection *c) {
    lock_acquire(&c->lock);
    int64_t result = c->error ? -c->error : c->state == TCP_SYN_SENT || c->state == TCP_CLOSED ? -ENOTCONN : 0;
    if (result == 0) finish(c);
    output(c);
    lock_release(&c->lock);
    return result;
}

void tcp_close(struct tcp_connection *c) {
    /* Like close() on Unix, this does not wait: what is in the send buffer
       and our FIN go out as they can, resent if needed, and the slot is
       freed after TIME_WAIT or the last ACK. */
    lock_acquire(&c->lock);
    lock_acquire(&table_lock);
    c->owned = false;
    lock_release(&table_lock);
    c->abandoned = true;
    /* Data that nobody read: they should not think that we took it. */
    bool unread = c->in.count > 0 && c->state != TCP_CLOSED && c->state != TCP_TIME_WAIT;
    if (unread) {
        send_reset(c->local, c->remote, c->local_port, c->remote_port, c->snd_nxt, c->rcv_nxt, TCP_ACK);
        break_connection(c, ECONNRESET);
    } else {
        if (c->state == TCP_FIN_WAIT_2) c->time_wait_until = now_us() + 2 * TIME_WAIT_US;
        finish(c);
        output(c);
        maybe_free(c, false);
    }
    lock_release(&c->lock);
}

void tcp_address_gone(struct net_addr local) {
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        if (__atomic_load_n(&c->state, __ATOMIC_RELAXED) == TCP_FREE) continue;
        lock_acquire(&c->lock);
        if (c->state != TCP_FREE && c->state != TCP_CLOSED && addr_equal(c->local, local)) {
            break_connection(c, ENETUNREACH);
        }
        lock_release(&c->lock);
    }
}

/* "10.0.2.15:80", or "[fe80::1]:80". */
static const char *end_text(struct net_addr a, uint16_t port, char out[INET_TEXT + 9]) {
    char *p = out;
    bool v4 = addr_is_v4(a);
    if (!v4) *p++ = '[';
    addr_text(a, p);
    p += strlen(p);
    if (!v4) *p++ = ']';
    *p++ = ':';
    char digits[5];
    int n = 0;
    do { digits[n++] = (char)('0' + port % 10); port /= 10; } while (port);
    while (n) *p++ = digits[--n];
    *p = '\0';
    return out;
}

void tcp_list(bool details) {
    char a[INET_TEXT + 9], b[INET_TEXT + 9];
    for (int i = 0; i < MAX_LISTENERS; i++) {
        lock_acquire(&table_lock);
        uint16_t port = listeners[i].port;
        int pending = listeners[i].pending;
        lock_release(&table_lock);
        if (port != 0) kprintf("tcp *:%u *:* LISTEN %d 0\n", port, pending);
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        if (__atomic_load_n(&c->state, __ATOMIC_RELAXED) == TCP_FREE) continue;
        /* Copy what we print, so we don't print with the lock held. */
        lock_acquire(&c->lock);
        enum tcp_state state = c->state;
        struct net_addr local = c->local, remote = c->remote;
        uint16_t local_port = c->local_port, remote_port = c->remote_port;
        uint32_t unread = c->in.count, unsent = c->out.count, srtt = c->srtt, rto = c->rto, cwnd = c->cwnd,
                 window = c->peer_window, mss = c->mss;
        bool sack = c->sack, stamps = c->timestamps;
        uint64_t again = c->segments_resent;
        lock_release(&c->lock);
        if (state == TCP_FREE) continue;
        kprintf("tcp %s %s %s %u %u\n", end_text(local, local_port, a), end_text(remote, remote_port, b),
                state_names[state], unread, unsent);
        if (!details) continue;
        kprintf("    rtt %u.%03u ms, rto %u ms, cwnd %u, their window %u, mss %u%s%s, %lu resent\n", srtt / 1000,
                srtt % 1000, rto / 1000, cwnd, window, mss, sack ? ", sack" : "", stamps ? ", timestamps" : "", again);
    }
    if (details) {
        kprintf("%lu timeouts, %lu fast retransmits, %lu segments resent, %lu kept out of order, %lu not let in\n",
                timeouts, fast_retransmits, resent, out_of_order, refused);
    }
}
