#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The bytes a TCP connection keeps: written and not acknowledged yet, or
   received and not read yet. A ring of pages, each allocated when the first
   byte goes into it and freed when the last one leaves, so a connection
   that is idle holds no memory, however big its window is. The caller has
   the connection's lock. */

#define TCP_BUFFER_PAGES 64
#define TCP_BUFFER_MAX   ((TCP_BUFFER_PAGES - 1) * 4096u)   /* the page that is half empty is one of them */

struct tcp_buffer {
    uint8_t *pages[TCP_BUFFER_PAGES];
    uint64_t start;                 /* bytes that have left since the beginning */
    uint32_t count;                 /* bytes in it, from start on */
};

/* Copy `length` bytes to `offset` bytes after the start, which may be past
   the end (a segment that arrived early). `count` does not change. Returns
   how many fitted in: fewer when memory runs out. */
size_t tcp_buffer_put(struct tcp_buffer *b, uint32_t offset, const void *data, size_t length);

/* Copy out `length` bytes from `offset` bytes after the start. */
void tcp_buffer_get(const struct tcp_buffer *b, uint32_t offset, void *out, size_t length);

/* Forget the first `length` bytes. */
void tcp_buffer_drop(struct tcp_buffer *b, uint32_t length);

/* Nothing is in it now, not even past the end: free its last page too. */
void tcp_buffer_trim(struct tcp_buffer *b);

/* Free all of it. */
void tcp_buffer_free(struct tcp_buffer *b);
