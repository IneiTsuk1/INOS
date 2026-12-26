#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Packets: the memory a network frame lives in, from the first copy to
   the last. TCP or UDP puts its data in one, each layer below adds its
   header in front, and the card sends it from there; a frame that arrives
   goes up the same way, without its data moving.

   Who has a packet owns it. Every call that sends one takes it over,
   whether it works or not. */

#define PACKET_HEADROOM 128         /* for headers: Ethernet 14, IPv6 40, TCP 60 */
#define PACKET_BUFFER   2048        /* two in a page */

struct device_guard;

struct packet {
    struct packet *next;            /* for whoever has it: a queue, or free ones */
    uint8_t *data;                  /* the first byte in use, inside buffer      */
    uint32_t length;                /* bytes in use                              */
    uint64_t physical;              /* where the buffer is, for the card         */
    uint8_t *checksum_start;        /* leave the checksum to the card: it adds up
                                       from here to the end, and puts the sum ... */
    uint16_t checksum_offset;       /* ... so many bytes further. NULL: it is done */
    bool checksum_ok;               /* received: the card has checked it         */
    bool loopback;                  /* it never left this machine                */
    uint8_t *buffer;                /* PACKET_BUFFER bytes, not next to this struct but in
                                       pages of their own: the card can write there */
} __attribute__((aligned(64)));

/* An empty packet: data points PACKET_HEADROOM into the buffer, length is
   0. NULL if there is no memory. Never waits. */
struct packet *packet_alloc(void);

/* An empty packet, but with data at the buffer's start: to receive into. */
struct packet *packet_alloc_receive(void);
void packet_free(struct packet *p);

/* Let a card reach the buffers of all packets, those to come too, and for good:
   letting it reach each one only while it has it would cost two trips through
   the IOMMU per frame. So it can read and change the frames of others, which
   it sends and receives anyway, but nothing else. False if out of memory. */
bool packet_let_reach(struct device_guard *card);

/* Add `size` bytes in front (a header), or take them off again. */
static inline void *packet_push(struct packet *p, size_t size) {
    p->data -= size;
    p->length += (uint32_t)size;
    return p->data;
}

static inline void packet_pull(struct packet *p, size_t size) {
    p->data += size;
    p->length -= (uint32_t)size;
}

/* Add `size` bytes at the end, for the caller to fill in. */
static inline void *packet_put(struct packet *p, size_t size) {
    uint8_t *end = p->data + p->length;
    p->length += (uint32_t)size;
    return end;
}

static inline uint64_t packet_physical(const struct packet *p) {
    return p->physical + (uint64_t)(p->data - p->buffer);
}

/* Work out a checksum that was left to the card, for a card that cannot. */
void packet_finish_checksum(struct packet *p);

/* Packets there are, and how many of them nobody uses now (about). */
void packet_counts(uint64_t *total, uint64_t *unused, uint64_t *failed);
