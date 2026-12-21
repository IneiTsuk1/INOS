#include "tcp.h"
#include "e1000e.h"
#include "lock.h"
#include "print.h"
#include "random.h"
#include "string.h"
#include "thread.h"
#include "timer.h"

/* Step 50: a TCP that keeps many segments in flight (a sliding window),
   slows down when segments are lost (congestion control), measures the
   round trip to set its timeouts, keeps segments that arrive out of
   order, delays and combines acknowledgements, lingers in TIME_WAIT, and
   can open connections as well as accept them. */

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

#define MAX_CONNECTIONS 8
#define RECEIVE_BUFFER 32768        /* also the most we let them send unread */
#define SEND_BUFFER 16384           /* written, not yet acknowledged         */
#define OUR_MSS 1460                /* 1500 - 20 (IPv4) - 20 (TCP)           */
#define RTO_INITIAL 1000000         /* microseconds: 1 s before the first measurement */
#define RTO_MIN 200000              /* Linux's minimum, 200 ms               */
#define RTO_MAX 60000000            /* 60 s                                  */
#define MAX_RETRIES 8               /* timeouts in a row before giving up    */
#define DELAYED_ACK 40000           /* acknowledge within 40 ms              */
#define TIME_WAIT_US 30000000       /* 30 s (twice the time a segment may live) */

struct tcp_connection {
    enum tcp_state state;
    bool owned;                     /* a thread holds it (accept or connect)  */
    bool accepted;                  /* tcp_accept has handed it out          */
    bool reset;                     /* they sent RST, or stopped answering   */
    bool peer_closed;               /* their FIN came: no more data          */
    bool closing;                   /* tcp_close was called: FIN after the data */
    bool fin_sent;                  /* our FIN is in flight                  */
    bool send_syn;                  /* send (again) our SYN or SYN+ACK       */
    bool ack_now;                   /* send an ACK without waiting           */
    bool fast_retransmit;           /* resend the first unacknowledged segment */
    bool probe;                     /* their window is 0: send one byte to ask */
    ip_addr remote;
    uint16_t remote_port, local_port;

    /* Sending. Bytes before snd_una are acknowledged; snd_una up to snd_nxt
       are in flight; the rest of the send buffer is not sent yet. snd_max
       is the furthest we have ever sent. */
    uint32_t iss, snd_una, snd_nxt, snd_max, fin_seq;
    uint8_t out[SEND_BUFFER];       /* a ring: byte snd_una is at out_start */
    size_t out_start, out_count;
    uint32_t peer_window;           /* how much they will take               */
    uint32_t snd_wl1, snd_wl2;      /* seq and ack of the segment it came in */
    uint16_t peer_mss;              /* the biggest segment they want         */
    uint32_t cwnd, ssthresh;        /* congestion window, slow-start threshold */
    int dupacks;                    /* the same ACK again: a segment is missing */

    /* Timers and the round trip, in microseconds. */
    uint64_t retransmit_at;         /* 0: no timer                           */
    uint64_t ack_due;               /* 0: no ACK owed                        */
    uint64_t time_wait_until;
    uint32_t rto, srtt, rttvar;     /* RFC 6298                              */
    bool timing;                    /* measuring the bytes that end at rtt_seq */
    uint32_t rtt_seq;
    uint64_t rtt_start;
    int retries;

    /* Receiving: rcv_nxt is the next byte we expect. in_count bytes are
       ready to read from in_start; bytes after them that arrived early are
       stored in place and marked in `have`. */
    uint32_t irs, rcv_nxt;
    uint8_t in[RECEIVE_BUFFER];
    uint8_t have[RECEIVE_BUFFER / 8];
    size_t in_start, in_count;
};

static struct tcp_connection connections[MAX_CONNECTIONS];
static uint16_t listening[4];
static uint16_t next_port = 49152;  /* ports for tcp_connect: 49152 and up */
static struct lock tcp_lock;        /* guards everything above */
LOCK_STATS(tcp, &tcp_lock, "tcp");
static uint64_t timeouts, fast_retransmits, out_of_order;

/* Sequence numbers wrap around at 2^32, so compare them by difference. */
static bool seq_before(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static bool seq_after(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static uint32_t max32(uint32_t a, uint32_t b) { return a > b ? a : b; }

/* Microseconds from the time-stamp counter, measured against the timer in
   tcp_init. A 10 ms timer tick is far too coarse for round trips. */
static uint64_t tsc_per_us = 1;

static uint64_t rdtsc(void) {
    uint32_t low, high;
    __asm__ volatile ("rdtsc" : "=a"(low), "=d"(high));
    return ((uint64_t)high << 32) | low;
}

static uint64_t now_us(void) {
    return rdtsc() / tsc_per_us;
}

static uint16_t window_of(const struct tcp_connection *c) {
    return (uint16_t)min32((uint32_t)(RECEIVE_BUFFER - c->in_count), 65535);
}

/* Does any of a segment of `length` (data, plus 1 for a FIN) starting at
   `seq` fall inside the room we have from rcv_nxt? Sequence numbers wrap,
   so this uses seq_before/seq_after, never < and >. */
static bool acceptable(const struct tcp_connection *c, uint32_t seq, size_t length) {
    uint32_t room = (uint32_t)(RECEIVE_BUFFER - c->in_count);
    uint32_t window_end = c->rcv_nxt + room;            /* one past the last byte */
    if (length == 0) {
        if (room == 0) return seq == c->rcv_nxt;
        return !seq_before(seq, c->rcv_nxt) && seq_before(seq, window_end);
    }
    if (room == 0) return false;                        /* even a probe: answer, don't keep */
    uint32_t last = seq + (uint32_t)length - 1;
    bool first_in = !seq_before(seq, c->rcv_nxt) && seq_before(seq, window_end);
    bool last_in = !seq_before(last, c->rcv_nxt) && seq_before(last, window_end);
    return first_in || last_in;
}

static bool is_listening(uint16_t port) {
    for (int i = 0; i < 4; i++) {
        if (listening[i] == port) return true;
    }
    return false;
}

bool tcp_listen(uint16_t port) {
    bool ok = false;
    lock_acquire(&tcp_lock);
    for (int i = 0; i < 4 && !ok && port != 0 && !is_listening(port); i++) {
        if (listening[i] == 0) {
            listening[i] = port;
            ok = true;
        }
    }
    lock_release(&tcp_lock);
    return ok;
}

/* A free slot. If there is none, the TIME_WAIT connection closest to
   its end: losing its last seconds is better than refusing a new one. */
static struct tcp_connection *new_connection(void) {
    struct tcp_connection *oldest = NULL;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        if (c->state == TCP_FREE) return c;
        if (c->state == TCP_TIME_WAIT &&
            (oldest == NULL || c->time_wait_until < oldest->time_wait_until)) {
            oldest = c;
        }
    }
    return oldest;
}

/* Set up a slot for a new connection, with a random first sequence number. */
static void start_connection(struct tcp_connection *c, ip_addr remote, uint16_t remote_port,
                             uint16_t local_port, enum tcp_state state) {
    memset(c, 0, sizeof(*c));
    c->state = state;
    c->remote = remote;
    c->remote_port = remote_port;
    c->local_port = local_port;
    c->iss = (uint32_t)random_u64();
    c->snd_una = c->iss;
    c->snd_nxt = c->snd_max = c->iss + 1;       /* a SYN counts as one byte */
    c->peer_mss = 536;                          /* until their SYN says otherwise */
    c->cwnd = 10 * OUR_MSS;                     /* RFC 6928's first window */
    c->ssthresh = 0xFFFFFFFF;
    c->rto = RTO_INITIAL;
    c->send_syn = true;
    c->retransmit_at = now_us() + c->rto;
}

/* Their SYN: where their bytes start, and its options. */
static void take_syn(struct tcp_connection *c, const struct tcp_header *h, const uint8_t *options,
                     size_t length) {
    c->irs = ntohl(h->seq);
    c->rcv_nxt = c->irs + 1;
    c->peer_window = ntohs(h->window);
    c->snd_wl1 = c->irs;
    c->snd_wl2 = c->iss;
    size_t i = 0;
    while (i < length && options[i] != 0) {            /* 0: end of options */
        if (options[i] == 1) { i++; continue; }         /* 1: padding        */
        if (i + 1 >= length || options[i + 1] < 2 || i + options[i + 1] > length) break;
        if (options[i] == 2 && options[i + 1] == 4) {   /* 2: MSS            */
            c->peer_mss = (uint16_t)min32((uint32_t)(options[i + 2] << 8 | options[i + 3]), OUR_MSS);
        }
        i += options[i + 1];
    }
}

/* When nothing more can happen on a connection that no thread holds, free it. */
static void maybe_free(struct tcp_connection *c) {
    if (!c->owned && (c->state == TCP_CLOSED || (c->reset && c->state != TCP_TIME_WAIT))) {
        c->state = TCP_FREE;
    }
}

/* ---- Sending ------------------------------------------------------------------------ */

struct segment {
    ip_addr to;
    uint16_t from_port, to_port;
    uint32_t seq, ack;
    uint8_t flags;
    uint16_t window;
    uint8_t data[OUR_MSS];
    size_t length;
};

static bool transmit(const struct segment *s) {
    uint8_t frame[FRAME_MAX];
    struct tcp_header *h = (struct tcp_header *)(frame + IP_PAYLOAD_OFFSET);
    size_t header = TCP_HEADER;
    if (s->flags & TCP_SYN) {
        /* Option 2 (MSS), 4 bytes: the biggest segment we take. */
        uint8_t *option = (uint8_t *)(h + 1);
        option[0] = 2;
        option[1] = 4;
        option[2] = OUR_MSS >> 8;
        option[3] = OUR_MSS & 0xFF;
        header += 4;
    }
    h->source_port = htons(s->from_port);
    h->destination_port = htons(s->to_port);
    h->seq = htonl(s->seq);
    h->ack = htonl(s->ack);
    h->data_offset = (uint8_t)((header / 4) << 4);
    h->flags = s->flags;
    h->window = htons(s->window);
    h->checksum = 0;
    h->urgent = 0;
    if (s->length > 0) memcpy((uint8_t *)h + header, s->data, s->length);
    size_t total = header + s->length;
    uint32_t pseudo = (net.address >> 16) + (net.address & 0xFFFF) + (s->to >> 16) +
                      (s->to & 0xFFFF) + IP_PROTOCOL_TCP + (uint32_t)total;
    h->checksum = ip_checksum(h, total, pseudo);
    return ip_send(s->to, IP_PROTOCOL_TCP, frame, total);
}

/* Copy `length` bytes of the send buffer, starting at sequence `seq`. */
static void copy_out(const struct tcp_connection *c, uint32_t seq, uint8_t *to, size_t length) {
    size_t at = c->out_start + (seq - c->snd_una);
    for (size_t i = 0; i < length; i++) to[i] = c->out[(at + i) % SEND_BUFFER];
}

/* With tcp_lock held: work out the next segment `c` should send, if any.
   The caller sends it after releasing the lock, since ip_send may wait. */
static bool next_segment(struct tcp_connection *c, struct segment *s) {
    s->to = c->remote;
    s->from_port = c->local_port;
    s->to_port = c->remote_port;
    s->ack = c->rcv_nxt;
    s->window = window_of(c);
    s->length = 0;

    if (c->send_syn) {
        c->send_syn = false;
        s->seq = c->iss;
        s->flags = c->state == TCP_SYN_SENT ? TCP_SYN : TCP_SYN | TCP_ACK;
        return true;
    }
    if (c->state == TCP_SYN_SENT || c->state == TCP_SYN_RECEIVED || c->state == TCP_FREE) {
        return false;
    }
    uint32_t data_end = c->snd_una + (uint32_t)c->out_count;   /* after the last byte written */
    if (c->fast_retransmit) {
        /* Three duplicate ACKs: the segment at snd_una was lost. Send it
           again now, without waiting for the timeout. */
        c->fast_retransmit = false;
        c->timing = false;                      /* Karn: never time a resent segment */
        s->seq = c->snd_una;
        s->length = min32(data_end - c->snd_una, c->peer_mss);
        s->flags = TCP_ACK;
        copy_out(c, s->seq, s->data, s->length);
        c->ack_due = 0;
        c->ack_now = false;
        if (s->length > 0) return true;
    }
    /* New data: as much as their window and our congestion window allow. */
    uint32_t in_flight = c->snd_nxt - c->snd_una;
    uint32_t limit = min32(c->peer_window, c->cwnd);
    if (c->probe && c->peer_window == 0 && in_flight == 0) limit = 1;   /* a window probe */
    uint32_t room = limit > in_flight ? limit - in_flight : 0;
    uint32_t unsent = seq_before(c->snd_nxt, data_end) ? data_end - c->snd_nxt : 0;
    uint32_t length = min32(min32(unsent, room), c->peer_mss);
    /* Nagle: while data is in flight, hold back a small segment until it is
       acknowledged or a full one has collected. Closing sends everything. */
    if (length > 0 && length < c->peer_mss && length == unsent && in_flight > 0 && !c->closing) {
        length = 0;
    }
    if (length > 0 && !c->fin_sent) {
        c->probe = false;
        s->seq = c->snd_nxt;
        s->length = length;
        s->flags = TCP_ACK | (length == unsent ? TCP_PSH : 0);
        copy_out(c, s->seq, s->data, s->length);
        c->snd_nxt += length;
        if (seq_after(c->snd_nxt, c->snd_max)) {
            /* New bytes, not a resend: time them if nothing else is timed. */
            if (!c->timing) {
                c->timing = true;
                c->rtt_seq = c->snd_nxt;
                c->rtt_start = now_us();
            }
            c->snd_max = c->snd_nxt;
        }
        if (c->retransmit_at == 0) c->retransmit_at = now_us() + c->rto;
        c->ack_due = 0;
        c->ack_now = false;
        return true;
    }
    /* Our FIN, once every byte written has been sent. */
    if (c->closing && !c->fin_sent && c->snd_nxt == data_end) {
        c->fin_sent = true;
        c->fin_seq = c->snd_nxt;
        s->seq = c->snd_nxt;
        s->flags = TCP_FIN | TCP_ACK;
        c->snd_nxt++;                           /* a FIN counts as one byte too */
        if (seq_after(c->snd_nxt, c->snd_max)) c->snd_max = c->snd_nxt;
        if (c->retransmit_at == 0) c->retransmit_at = now_us() + c->rto;
        c->ack_due = 0;
        c->ack_now = false;
        return true;
    }
    /* Nothing to send, but an acknowledgement is owed. */
    if (c->ack_now || (c->ack_due != 0 && now_us() >= c->ack_due)) {
        c->ack_now = false;
        c->ack_due = 0;
        s->seq = c->snd_nxt;
        s->flags = TCP_ACK;
        return true;
    }
    return false;
}

/* Send whatever `c` has ready, one segment at a time. Call without the lock. */
static void output(struct tcp_connection *c) {
    for (;;) {
        struct segment s;
        lock_acquire(&tcp_lock);
        bool go = next_segment(c, &s);
        lock_release(&tcp_lock);
        if (!go) return;
        transmit(&s);
    }
}

/* ---- Receiving (on the net thread) ------------------------------------------------- */

static struct tcp_connection *find(ip_addr remote, uint16_t remote_port, uint16_t local_port) {
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        if (c->state != TCP_FREE && c->remote == remote && c->remote_port == remote_port &&
            c->local_port == local_port) {
            return c;
        }
    }
    return NULL;
}

/* A new round-trip measurement, in microseconds (RFC 6298). */
static void rtt_sample(struct tcp_connection *c, uint32_t rtt) {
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

/* They acknowledged everything before `ack`. */
static void acknowledged(struct tcp_connection *c, uint32_t ack) {
    uint32_t acked = ack - c->snd_una;
    uint32_t data = min32(acked, (uint32_t)c->out_count);   /* the rest is our FIN */
    c->out_start = (c->out_start + data) % SEND_BUFFER;
    c->out_count -= data;
    c->snd_una = ack;
    if (seq_before(c->snd_nxt, ack)) c->snd_nxt = ack;
    if (c->timing && !seq_before(ack, c->rtt_seq)) {
        c->timing = false;
        rtt_sample(c, (uint32_t)(now_us() - c->rtt_start));
    }
    /* Slow start: one more segment per ACK, doubling each round trip. Past
       ssthresh, congestion avoidance: about one more per round trip. */
    if (c->cwnd < c->ssthresh) c->cwnd += min32(acked, c->peer_mss);
    else c->cwnd += max32(c->peer_mss * c->peer_mss / c->cwnd, 1);
    /* No more can ever be in flight than the send buffer holds, so a
       bigger window would mean nothing (and would grow without end). */
    if (c->cwnd > SEND_BUFFER) c->cwnd = SEND_BUFFER;
    c->dupacks = 0;
    c->retries = 0;
    c->retransmit_at = c->snd_una == c->snd_nxt ? 0 : now_us() + c->rto;
}

/* Keep `length` bytes that start at sequence `seq`, if they fit in our
   window. Bytes in order become readable; early ones wait in place. */
static void store(struct tcp_connection *c, uint32_t seq, const uint8_t *data, size_t length) {
    if (seq_before(seq, c->rcv_nxt)) {                  /* some we already have */
        uint32_t skip = c->rcv_nxt - seq;
        if (skip >= length) return;
        seq += skip;
        data += skip;
        length -= skip;
    }
    uint32_t offset = seq - c->rcv_nxt;                 /* how far past the next byte */
    size_t room = RECEIVE_BUFFER - c->in_count;
    if (offset >= room) return;
    if (length > room - offset) length = room - offset;
    if (offset > 0) out_of_order++;
    for (size_t i = 0; i < length; i++) {
        size_t at = (c->in_start + c->in_count + offset + i) % RECEIVE_BUFFER;
        c->in[at] = data[i];
        c->have[at / 8] |= (uint8_t)(1 << (at % 8));
    }
    /* Move every byte that is now in order to the readable part. */
    for (;;) {
        size_t at = (c->in_start + c->in_count) % RECEIVE_BUFFER;
        if (c->in_count == RECEIVE_BUFFER || !(c->have[at / 8] & (1 << (at % 8)))) break;
        c->have[at / 8] &= (uint8_t)~(1 << (at % 8));
        c->in_count++;
        c->rcv_nxt++;
    }
}

void tcp_receive(ip_addr from, ip_addr to, const uint8_t *data, size_t length) {
    if (length < TCP_HEADER) return;
    const struct tcp_header *h = (const struct tcp_header *)data;
    size_t header = (size_t)(h->data_offset >> 4) * 4;
    if (header < TCP_HEADER || header > length) return;
    uint32_t pseudo = (from >> 16) + (from & 0xFFFF) + (to >> 16) + (to & 0xFFFF) +
                      IP_PROTOCOL_TCP + (uint32_t)length;
    if (ip_checksum(data, length, pseudo) != 0) return;     /* damaged */

    uint16_t remote_port = ntohs(h->source_port), local_port = ntohs(h->destination_port);
    uint32_t seq = ntohl(h->seq), ack = ntohl(h->ack);
    uint8_t flags = h->flags;
    const uint8_t *payload = data + header;
    size_t payload_length = length - header;

    lock_acquire(&tcp_lock);
    struct tcp_connection *c = find(from, remote_port, local_port);

    if (c == NULL) {
        struct segment s = { .to = from, .from_port = local_port, .to_port = remote_port };
        bool send_reset = false;
        if ((flags & (TCP_SYN | TCP_ACK | TCP_RST)) == TCP_SYN && is_listening(local_port) &&
            (c = new_connection()) != NULL) {
            /* Someone wants to connect: remember them, answer SYN+ACK. */
            start_connection(c, from, remote_port, local_port, TCP_SYN_RECEIVED);
            take_syn(c, h, data + TCP_HEADER, header - TCP_HEADER);
        } else if (!(flags & TCP_RST)) {
            /* Nobody here: say so with RST, as the standard asks. */
            if (flags & TCP_ACK) {
                s.seq = ack;
                s.flags = TCP_RST;
            } else {
                s.ack = seq + (uint32_t)payload_length + ((flags & TCP_SYN) ? 1 : 0) +
                        ((flags & TCP_FIN) ? 1 : 0);
                s.flags = TCP_RST | TCP_ACK;
            }
            send_reset = true;
        }
        lock_release(&tcp_lock);
        if (send_reset) transmit(&s);
        else if (c != NULL) output(c);
        return;
    }

    if (c->state == TCP_SYN_SENT) {
        /* Waiting for SYN+ACK to our SYN. */
        bool our_ack = (flags & TCP_ACK) && ack == c->iss + 1;
        if ((flags & TCP_RST) && our_ack) {
            c->reset = true;                    /* "connection refused" */
            c->state = TCP_CLOSED;
        } else if ((flags & TCP_SYN) && our_ack) {
            take_syn(c, h, data + TCP_HEADER, header - TCP_HEADER);
            c->snd_una = c->iss + 1;
            c->retransmit_at = 0;
            c->state = TCP_ESTABLISHED;
            c->ack_now = true;                  /* the third part of the handshake */
        }
        lock_release(&tcp_lock);
        output(c);
        return;
    }

    if (flags & TCP_RST) {
        /* Only believe an RST that fits where we are in their stream. */
        if (seq == c->rcv_nxt) {
            c->reset = true;
            c->state = TCP_CLOSED;
            maybe_free(c);
        }
        lock_release(&tcp_lock);
        return;
    }

    if (flags & TCP_SYN) {
        /* Their SYN again: our SYN+ACK was lost. Send it again. */
        if (c->state == TCP_SYN_RECEIVED && seq == c->irs) c->send_syn = true;
        lock_release(&tcp_lock);
        output(c);
        return;
    }

    /* Is any of the segment inside our receive window (RFC 9293, 3.10.7.4)?
       If not, it is an old repeat or a forgery: say where we are with an
       ACK, and use nothing in it, not even its ACK number. */
    if (!acceptable(c, seq, payload_length + ((flags & TCP_FIN) ? 1 : 0))) {
        if (c->state == TCP_TIME_WAIT && (flags & TCP_FIN)) {
            c->time_wait_until = now_us() + TIME_WAIT_US;   /* their FIN again */
        }
        c->ack_now = true;
        lock_release(&tcp_lock);
        output(c);
        return;
    }

    if (flags & TCP_ACK) {
        if (c->state == TCP_SYN_RECEIVED) {
            if (ack != c->iss + 1) {
                lock_release(&tcp_lock);
                return;
            }
            c->snd_una = c->iss + 1;
            c->retransmit_at = 0;
            c->state = TCP_ESTABLISHED;         /* the handshake is done */
        }
        if (seq_after(ack, c->snd_max)) {
            /* An ACK for bytes we never sent: answer with ours, ignore it. */
            c->ack_now = true;
            lock_release(&tcp_lock);
            output(c);
            return;
        }
        /* Take their window only from a segment newer than the one we last
           took it from, so a late, reordered segment cannot change it
           (RFC 9293's SND.WL1 and SND.WL2). */
        uint32_t old_window = c->peer_window;
        if (!seq_before(ack, c->snd_una) &&
            (seq_after(seq, c->snd_wl1) || (seq == c->snd_wl1 && !seq_before(ack, c->snd_wl2)))) {
            c->peer_window = ntohs(h->window);
            c->snd_wl1 = seq;
            c->snd_wl2 = ack;
        }
        if (seq_after(ack, c->snd_una)) {
            acknowledged(c, ack);
        } else if (ack == c->snd_una && payload_length == 0 && !(flags & TCP_FIN) &&
                   c->snd_nxt != c->snd_una && c->peer_window == old_window) {
            /* A duplicate ACK: they got something after a gap. The third
               one means a segment is lost: resend it now, and halve. */
            if (++c->dupacks == 3) {
                uint32_t in_flight = c->snd_nxt - c->snd_una;
                c->ssthresh = max32(in_flight / 2, 2 * c->peer_mss);
                c->cwnd = c->ssthresh;
                c->fast_retransmit = true;
                fast_retransmits++;
            }
        }
        bool fin_acked = c->fin_sent && !seq_before(c->snd_una, c->fin_seq + 1);
        if (fin_acked) {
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
    }

    bool can_receive = c->state == TCP_ESTABLISHED || c->state == TCP_FIN_WAIT_1 ||
                       c->state == TCP_FIN_WAIT_2;
    if (payload_length > 0 && can_receive) {
        uint32_t before = c->rcv_nxt;
        store(c, seq, payload, payload_length);
        /* Acknowledge at once if this segment was not the next one in
           order (so they learn where we are), if it filled a gap, or if
           an ACK was already owed: every second segment. Otherwise wait up
           to 40 ms, in case our answer can carry the ACK. */
        if (seq != before || c->rcv_nxt != seq + (uint32_t)payload_length || c->ack_due != 0) {
            c->ack_now = true;
        } else {
            c->ack_due = now_us() + DELAYED_ACK;
        }
    } else if (payload_length > 0) {
        c->ack_now = true;
    }

    /* Their FIN, if it comes right after the data we have. */
    if ((flags & TCP_FIN) && seq + (uint32_t)payload_length == c->rcv_nxt - (c->peer_closed ? 1 : 0) &&
        c->state != TCP_SYN_RECEIVED) {
        if (!c->peer_closed) {
            c->rcv_nxt++;                           /* a FIN counts as one byte too */
            c->peer_closed = true;
            if (c->state == TCP_ESTABLISHED) c->state = TCP_CLOSE_WAIT;
            else if (c->state == TCP_FIN_WAIT_1) c->state = TCP_CLOSING;
            else if (c->state == TCP_FIN_WAIT_2) c->state = TCP_TIME_WAIT;
        }
        if (c->state == TCP_TIME_WAIT) c->time_wait_until = now_us() + TIME_WAIT_US;
        c->ack_now = true;                          /* also when it is a repeat */
    } else if (flags & TCP_FIN) {
        /* A FIN after a gap. We do not keep it: it only counts once all the
           data before it is here, and they will send it again. Tell them
           at once where we are, as for any segment out of order. */
        c->ack_now = true;
    }
    maybe_free(c);
    bool more = c->state != TCP_FREE;
    lock_release(&tcp_lock);
    if (more) output(c);
}

/* ---- Timers: one thread looks at every connection every 10 ms ----------------------- */

static void timeout(struct tcp_connection *c) {
    if (++c->retries > MAX_RETRIES) {
        c->reset = true;                    /* they stopped answering */
        c->state = TCP_CLOSED;
        c->retransmit_at = 0;
        maybe_free(c);
        return;
    }
    c->rto = min32(c->rto * 2, RTO_MAX);    /* wait twice as long next time */
    c->retransmit_at = now_us() + c->rto;
    c->timing = false;
    if (c->state == TCP_SYN_SENT || c->state == TCP_SYN_RECEIVED) {
        c->send_syn = true;
        return;
    }
    if (c->peer_window == 0 && c->snd_nxt == c->snd_una) {
        c->probe = true;                    /* not a loss: ask if they have room yet */
        return;
    }
    if (c->snd_nxt == c->snd_una) {         /* nothing in flight after all */
        c->retransmit_at = 0;
        return;
    }
    /* Something was lost: start again from the first unacknowledged byte,
       one segment at a time (RFC 5681). */
    timeouts++;
    c->ssthresh = max32((c->snd_nxt - c->snd_una) / 2, 2 * c->peer_mss);
    c->cwnd = c->peer_mss;
    c->snd_nxt = c->snd_una;
    if (c->fin_sent && seq_before(c->snd_una, c->fin_seq + 1)) c->fin_sent = false;
    c->dupacks = 0;
}

static void tcp_timer_main(void *arg) {
    (void)arg;
    for (;;) {
        thread_sleep(10);
        bool busy[MAX_CONNECTIONS];
        uint64_t now = now_us();
        lock_acquire(&tcp_lock);
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            struct tcp_connection *c = &connections[i];
            busy[i] = false;
            if (c->state == TCP_FREE) continue;
            if (c->state == TCP_TIME_WAIT || (c->state == TCP_FIN_WAIT_2 && !c->owned)) {
                if (now >= c->time_wait_until) c->state = TCP_FREE;
                continue;
            }
            if (c->retransmit_at != 0 && now >= c->retransmit_at) timeout(c);
            /* Data waiting while their window is 0: ask now and then. */
            if (c->state != TCP_FREE && c->peer_window == 0 && c->out_count > 0 &&
                c->retransmit_at == 0) {
                c->retransmit_at = now + c->rto;
            }
            busy[i] = c->state != TCP_FREE;
        }
        lock_release(&tcp_lock);
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            if (busy[i]) output(&connections[i]);
        }
    }
}

void tcp_init(void) {
    uint64_t start = rdtsc();
    thread_sleep(100);
    tsc_per_us = (rdtsc() - start) / 100000;
    if (tsc_per_us == 0) tsc_per_us = 1;
    thread_create("tcp", tcp_timer_main, NULL);
}

/* ---- The calls a program makes (on its own thread) ----------------------------------- */

struct tcp_connection *tcp_accept(uint16_t port) {
    for (;;) {
        lock_acquire(&tcp_lock);
        for (int i = 0; i < MAX_CONNECTIONS; i++) {
            struct tcp_connection *c = &connections[i];
            if (c->local_port == port && !c->accepted && !c->owned &&
                (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT)) {
                c->accepted = true;
                c->owned = true;
                lock_release(&tcp_lock);
                return c;
            }
        }
        lock_release(&tcp_lock);
        /* A real kernel puts the thread on a wait queue that the net
           thread wakes. Like arp_resolve, we look again every 10 ms. */
        thread_sleep(10);
    }
}

bool tcp_accept_ready(uint16_t port) {
    bool ready = false;
    lock_acquire(&tcp_lock);
    for (int i = 0; i < MAX_CONNECTIONS && !ready; i++) {      /* as tcp_accept */
        struct tcp_connection *c = &connections[i];
        ready = c->local_port == port && !c->accepted && !c->owned &&
                (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT);
    }
    lock_release(&tcp_lock);
    return ready;
}

void tcp_ready(struct tcp_connection *c, bool *readable, bool *writable, bool *broken) {
    lock_acquire(&tcp_lock);
    bool over = c->reset || c->peer_closed || c->state == TCP_CLOSED;   /* as tcp_read */
    bool open = !c->reset && (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT);
    *readable = c->in_count > 0 || over;
    *writable = open && c->out_count < SEND_BUFFER;                     /* as tcp_write */
    *broken = c->reset;
    lock_release(&tcp_lock);
}

struct tcp_connection *tcp_open(ip_addr to, uint16_t port) {
    lock_acquire(&tcp_lock);
    struct tcp_connection *c = new_connection();
    if (c != NULL) {
        uint16_t local_port;
        do {                                    /* a port no connection to `to` uses */
            local_port = next_port;
            next_port = next_port == 65535 ? 49152 : next_port + 1;
        } while (find(to, port, local_port) != NULL);
        start_connection(c, to, port, local_port, TCP_SYN_SENT);
        c->owned = true;
    }
    lock_release(&tcp_lock);
    if (c != NULL) output(c);                   /* the SYN */
    return c;
}

bool tcp_wait_open(struct tcp_connection *c, uint64_t ms) {
    uint64_t give_up = timer_ticks() + ms / 10;
    for (;;) {
        lock_acquire(&tcp_lock);
        bool open = c->state == TCP_ESTABLISHED;
        bool failed = !open && (c->reset || c->state == TCP_CLOSED || timer_ticks() >= give_up);
        lock_release(&tcp_lock);
        if (open) return true;
        if (failed) return false;
        thread_sleep(10);
    }
}

struct tcp_connection *tcp_connect(ip_addr to, uint16_t port, uint64_t ms) {
    struct tcp_connection *c = tcp_open(to, port);
    if (c != NULL && !tcp_wait_open(c, ms)) {
        tcp_close(c);                           /* gives the slot back */
        c = NULL;
    }
    return c;
}

void tcp_peer(const struct tcp_connection *c, ip_addr *ip, uint16_t *port) {
    *ip = c->remote;
    *port = c->remote_port;
}

int64_t tcp_read(struct tcp_connection *c, void *buffer, size_t size, uint64_t ms) {
    uint64_t give_up = timer_ticks() + ms / 10;     /* ms 0: no limit (step 51) */
    for (;;) {
        lock_acquire(&tcp_lock);
        if (c->in_count > 0) {
            bool was_small = window_of(c) < c->peer_mss;
            size_t n = c->in_count < size ? c->in_count : size;
            for (size_t i = 0; i < n; i++) {
                ((uint8_t *)buffer)[i] = c->in[(c->in_start + i) % RECEIVE_BUFFER];
            }
            c->in_start = (c->in_start + n) % RECEIVE_BUFFER;
            c->in_count -= n;
            /* If our window had shrunk below a segment, tell them it opened. */
            if (was_small && window_of(c) >= c->peer_mss) c->ack_now = true;
            lock_release(&tcp_lock);
            output(c);
            return (int64_t)n;
        }
        bool over = c->reset || c->peer_closed || c->state == TCP_CLOSED;
        bool reset = c->reset;
        lock_release(&tcp_lock);
        if (over) return reset ? -1 : 0;
        if (ms != 0 && timer_ticks() >= give_up) return -1;
        thread_sleep(10);
    }
}

bool tcp_write(struct tcp_connection *c, const void *data, size_t length) {
    const uint8_t *bytes = data;
    while (length > 0) {
        lock_acquire(&tcp_lock);
        bool open = !c->reset && (c->state == TCP_ESTABLISHED || c->state == TCP_CLOSE_WAIT);
        size_t n = 0;
        if (open) {
            /* Copy what fits into the send buffer; output sends it as
               their window and the congestion window allow. */
            n = SEND_BUFFER - c->out_count;
            if (n > length) n = length;
            for (size_t i = 0; i < n; i++) {
                c->out[(c->out_start + c->out_count + i) % SEND_BUFFER] = bytes[i];
            }
            c->out_count += n;
        }
        lock_release(&tcp_lock);
        if (!open) return false;
        output(c);
        bytes += n;
        length -= n;
        if (length > 0 && n == 0) thread_sleep(10);     /* full: wait for ACKs */
    }
    return true;
}

void tcp_close(struct tcp_connection *c) {
    /* Like close() on Unix, this does not wait: the data still in the send
       buffer and our FIN go out from the timer thread, within 10 ms, resent
       if needed, and the slot is freed after TIME_WAIT or the last ACK. It
       does not send anything itself, because sending can wait for ARP, and
       tcp_close must never wait. */
    lock_acquire(&tcp_lock);
    c->owned = false;
    c->closing = true;
    if (c->state == TCP_ESTABLISHED) c->state = TCP_FIN_WAIT_1;
    else if (c->state == TCP_CLOSE_WAIT) c->state = TCP_LAST_ACK;
    else if (c->state == TCP_SYN_RECEIVED || c->state == TCP_SYN_SENT) c->state = TCP_CLOSED;
    maybe_free(c);
    lock_release(&tcp_lock);
}

void tcp_unlisten(uint16_t port) {
    lock_acquire(&tcp_lock);
    for (int i = 0; i < 4; i++) {
        if (listening[i] == port) listening[i] = 0;
    }
    /* Connections that arrived but were never accepted: nobody ever will
       now. Close them like tcp_close does; the timer thread says goodbye. */
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        if (c->state != TCP_FREE && c->local_port == port && !c->accepted && !c->owned &&
            !c->closing) {
            c->closing = true;
            if (c->state == TCP_ESTABLISHED) c->state = TCP_FIN_WAIT_1;
            else if (c->state == TCP_CLOSE_WAIT) c->state = TCP_LAST_ACK;
            else if (c->state == TCP_SYN_RECEIVED) c->state = TCP_CLOSED;
            maybe_free(c);
        }
    }
    lock_release(&tcp_lock);
}

void tcp_list(void) {
    char a[16], b[16];
    bool any = false;
    /* Copy what we print, so we don't print with the lock held. */
    struct {
        enum tcp_state state;
        ip_addr remote;
        uint16_t local_port, remote_port;
        uint32_t srtt, rto, cwnd, in_flight;
    } copy[MAX_CONNECTIONS];
    lock_acquire(&tcp_lock);
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        struct tcp_connection *c = &connections[i];
        copy[i].state = c->state;
        copy[i].remote = c->remote;
        copy[i].local_port = c->local_port;
        copy[i].remote_port = c->remote_port;
        copy[i].srtt = c->srtt;
        copy[i].rto = c->rto;
        copy[i].cwnd = c->cwnd;
        copy[i].in_flight = c->snd_nxt - c->snd_una;
    }
    uint16_t ports[4];
    memcpy(ports, listening, sizeof(ports));
    uint64_t lost = timeouts, fast = fast_retransmits, early = out_of_order;
    lock_release(&tcp_lock);
    for (int i = 0; i < 4; i++) {
        if (ports[i] != 0) {
            kprintf("tcp  %s:%u  *:*  LISTEN\n", ip_text(net.address, a), ports[i]);
            any = true;
        }
    }
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        if (copy[i].state == TCP_FREE) continue;
        kprintf("tcp  %s:%u  %s:%u  %s\n", ip_text(net.address, a), copy[i].local_port,
                ip_text(copy[i].remote, b), copy[i].remote_port, state_names[copy[i].state]);
        kprintf("     rtt %u.%03u ms  rto %u ms  cwnd %u  in flight %u\n", copy[i].srtt / 1000,
                copy[i].srtt % 1000, copy[i].rto / 1000, copy[i].cwnd, copy[i].in_flight);
        any = true;
    }
    if (!any) kprintf("no TCP connections\n");
    kprintf("%lu timeouts, %lu fast retransmits, %lu segments kept out of order\n", lost, fast,
            early);
}
