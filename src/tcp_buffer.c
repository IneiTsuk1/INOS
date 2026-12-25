#include "tcp_buffer.h"
#include "memory.h"
#include "pmm.h"
#include "string.h"

static uint32_t page_of(uint64_t at) {
    return (uint32_t)(at / PAGE_SIZE % TCP_BUFFER_PAGES);
}

static size_t piece(uint64_t at, size_t length) {
    size_t left = PAGE_SIZE - at % PAGE_SIZE;       /* in this page */
    return length < left ? length : left;
}

size_t tcp_buffer_put(struct tcp_buffer *b, uint32_t offset, const void *data, size_t length) {
    const uint8_t *in = data;
    size_t done = 0;
    while (done < length) {
        uint64_t at = b->start + offset + done;
        uint8_t **page = &b->pages[page_of(at)];
        if (*page == NULL) {
            uint64_t physical = pmm_alloc_page();
            if (physical == 0) break;
            *page = phys_to_virt(physical);
        }
        size_t n = piece(at, length - done);
        memcpy(*page + at % PAGE_SIZE, in + done, n);
        done += n;
    }
    return done;
}

void tcp_buffer_get(const struct tcp_buffer *b, uint32_t offset, void *out, size_t length) {
    uint8_t *to = out;
    for (size_t done = 0; done < length; ) {
        uint64_t at = b->start + offset + done;
        size_t n = piece(at, length - done);
        memcpy(to + done, b->pages[page_of(at)] + at % PAGE_SIZE, n);
        done += n;
    }
}

static void free_page(struct tcp_buffer *b, uint32_t i) {
    if (b->pages[i] == NULL) return;
    pmm_free_page((uint64_t)b->pages[i] - hhdm_offset);
    b->pages[i] = NULL;
}

void tcp_buffer_drop(struct tcp_buffer *b, uint32_t length) {
    uint64_t end = b->start + length;
    for (uint64_t page = b->start / PAGE_SIZE; page < end / PAGE_SIZE; page++) {
        free_page(b, (uint32_t)(page % TCP_BUFFER_PAGES));
    }
    b->start = end;
    b->count -= length;
}

void tcp_buffer_trim(struct tcp_buffer *b) {
    free_page(b, page_of(b->start));
}

void tcp_buffer_free(struct tcp_buffer *b) {
    for (uint32_t i = 0; i < TCP_BUFFER_PAGES; i++) free_page(b, i);
    b->count = 0;
}
