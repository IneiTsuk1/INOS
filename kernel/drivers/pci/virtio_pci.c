#include "virtio_pci.h"
#include "dma.h"
#include "memory.h"
#include "string.h"
#include "tsc.h"

/* The capabilities that say where the registers are. */
#define CAP_VENDOR 0x09
#define CAP_TYPE   3                    /* bytes from its start: which registers, */
#define CAP_BAR    4                    /* in which BAR, */
#define CAP_OFFSET 8                    /* from where, */
#define CAP_LENGTH 12                   /* and how many bytes */
#define CAP_NOTIFY_STEP 16
#define TYPE_COMMON 1
#define TYPE_NOTIFY 2
#define TYPE_DEVICE 4

/* The common registers. */
#define COMMON_BYTES        56
#define DEVICE_FEATURE_PART 0
#define DEVICE_FEATURE      4
#define DRIVER_FEATURE_PART 8
#define DRIVER_FEATURE      12
#define CONFIG_VECTOR       16
#define QUEUE_COUNT         18
#define STATUS              20
#define QUEUE_SELECT        22
#define QUEUE_SIZE          24
#define QUEUE_VECTOR        26
#define QUEUE_ENABLE        28
#define QUEUE_NOTIFY        30
#define QUEUE_DESC          32
#define QUEUE_AVAIL         40
#define QUEUE_USED          48
#define NO_VECTOR           0xFFFF

#define STATUS_ACKNOWLEDGE 1
#define STATUS_DRIVER      2
#define STATUS_DRIVER_OK   4
#define STATUS_FEATURES_OK 8

#define AVAIL_NO_INTERRUPT 1
#define RESET_MS 100                    /* how long a reset may take */
#define MOST_REGISTERS (1u << 20)

static uint8_t  get8(const struct virtio *v, int at)  { return v->common[at]; }
static uint16_t get16(const struct virtio *v, int at) { return *(volatile uint16_t *)(v->common + at); }
static uint32_t get32(const struct virtio *v, int at) { return *(volatile uint32_t *)(v->common + at); }
static void set8(struct virtio *v, int at, uint8_t x)   { v->common[at] = x; }
static void set16(struct virtio *v, int at, uint16_t x) { *(volatile uint16_t *)(v->common + at) = x; }
static void set32(struct virtio *v, int at, uint32_t x) { *(volatile uint32_t *)(v->common + at) = x; }
static void set64(struct virtio *v, int at, uint64_t x) {       /* in halves, as the standard says */
    set32(v, at, (uint32_t)x);
    set32(v, at + 4, (uint32_t)(x >> 32));
}

bool virtio_map(struct virtio *v, struct device *device) {
    const struct pci_device *p = &device->pci;
    memset(v, 0, sizeof(*v));
    v->device = device;
    if (!(pci_read32(p->bus, p->device, p->function, 0x04) & (1u << 20))) return false;      /* no capabilities */
    uint8_t at = (uint8_t)(pci_read32(p->bus, p->device, p->function, 0x34) & 0xFC);
    for (int n = 0; at >= 0x40 && n < 48; n++) {                /* bounded: the list is the device's word */
        uint32_t head = pci_read32(p->bus, p->device, p->function, at);
        uint8_t type = (uint8_t)(head >> (8 * CAP_TYPE)), next = (uint8_t)(head >> 8) & 0xFC;
        if ((uint8_t)head == CAP_VENDOR && at + CAP_LENGTH + 4 <= 256) {
            int bar = (int)(pci_read32(p->bus, p->device, p->function, (uint8_t)(at + CAP_BAR)) & 0xFF);
            uint32_t offset = pci_read32(p->bus, p->device, p->function, (uint8_t)(at + CAP_OFFSET));
            uint32_t length = pci_read32(p->bus, p->device, p->function, (uint8_t)(at + CAP_LENGTH));
            volatile uint8_t **where = type == TYPE_COMMON ? &v->common : type == TYPE_NOTIFY ? &v->notify
                                     : type == TYPE_DEVICE ? &v->config : NULL;
            bool fits = bar < 6 && length >= (type == TYPE_COMMON ? COMMON_BYTES : 4) && offset % 4 == 0;
            if (where && *where == NULL && fits) {              /* the first of a kind is the one to use */
                if (length > MOST_REGISTERS) length = MOST_REGISTERS;
                *where = device_map_bar(device, bar, offset, length);
                if (*where == NULL) return false;
                if (type == TYPE_DEVICE) v->config_bytes = length;
                if (type == TYPE_NOTIFY && at + CAP_NOTIFY_STEP + 4 <= 256) {
                    v->notify_bytes = length;
                    v->notify_step = pci_read32(p->bus, p->device, p->function, (uint8_t)(at + CAP_NOTIFY_STEP));
                }
            }
        }
        at = next;
    }
    return v->common && v->notify && v->notify_bytes;
}

bool virtio_reset(struct virtio *v) {
    if (get8(v, STATUS) == 0) return true;                  /* it is as after a reset already */
    set8(v, STATUS, 0);
    uint64_t end = tsc_now() + RESET_MS * tsc_per_ms;
    while (get8(v, STATUS) != 0) {
        if (tsc_now() >= end) return false;
        __asm__ volatile ("pause");
    }
    return true;
}

bool virtio_begin(struct virtio *v, uint64_t *features) {
    if (!virtio_reset(v)) return false;
    set8(v, STATUS, STATUS_ACKNOWLEDGE);
    set8(v, STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER);
    uint64_t offered = 0;
    for (uint32_t part = 0; part < 2; part++) {
        set32(v, DEVICE_FEATURE_PART, part);
        offered |= (uint64_t)get32(v, DEVICE_FEATURE) << (32 * part);
    }
    if (!(offered & VIRTIO_VERSION_1)) return false;
    *features = offered & (*features | VIRTIO_VERSION_1 | VIRTIO_ACCESS_PLATFORM);
    for (uint32_t part = 0; part < 2; part++) {
        set32(v, DRIVER_FEATURE_PART, part);
        set32(v, DRIVER_FEATURE, (uint32_t)(*features >> (32 * part)));
    }
    set8(v, STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK);
    if (!(get8(v, STATUS) & STATUS_FEATURES_OK)) return false;
    set16(v, CONFIG_VECTOR, NO_VECTOR);
    return true;
}

/* Where the used ring starts: behind the descriptors and the available ring. */
static uint32_t used_offset(uint16_t size) {
    return (uint32_t)((sizeof(struct virtio_desc) * size + 6 + 2u * size + 3) & ~3u);
}

bool virtio_queue_make(struct virtio *v, struct virtio_queue *q, uint16_t number, uint16_t most) {
    memset(q, 0, sizeof(*q));
    if (number >= get16(v, QUEUE_COUNT)) return false;
    set16(v, QUEUE_SELECT, number);
    uint16_t size = get16(v, QUEUE_SIZE);
    if (size == 0 || (size & (size - 1))) return false;
    if (size > most) size = most;                           /* `most` is a power of two as well */
    uint64_t at = (uint64_t)get16(v, QUEUE_NOTIFY) * v->notify_step;
    if (at % 2 || at + 2 > v->notify_bytes) return false;
    uint64_t pages = align_up(used_offset(size) + 6 + 8ull * size) / PAGE_SIZE;
    uint8_t *memory = dma_alloc(v->device->guard, pages, PAGE_SIZE, &q->phys);
    if (memory == NULL) return false;
    q->number = number;
    q->size = size;
    q->desc = (struct virtio_desc *)memory;
    q->avail = (volatile uint16_t *)(memory + sizeof(struct virtio_desc) * size);
    q->used = (volatile uint16_t *)(memory + used_offset(size));
    q->notify = (volatile uint16_t *)(v->notify + at);
    return true;
}

bool virtio_queue_start(struct virtio *v, struct virtio_queue *q, int vector, bool *interrupts) {
    memset(q->desc, 0, used_offset(q->size) + 6 + 8u * q->size);
    q->offered = 0;
    set16(v, QUEUE_SELECT, q->number);
    if (get16(v, QUEUE_SIZE) < q->size) return false;       /* it had more before */
    set16(v, QUEUE_SIZE, q->size);
    set64(v, QUEUE_DESC, q->phys);
    set64(v, QUEUE_AVAIL, q->phys + sizeof(struct virtio_desc) * q->size);
    set64(v, QUEUE_USED, q->phys + used_offset(q->size));
    set16(v, QUEUE_VECTOR, vector < 0 ? NO_VECTOR : (uint16_t)vector);
    *interrupts = vector >= 0 && get16(v, QUEUE_VECTOR) == vector;      /* it reads NO_VECTOR if it could not */
    if (!*interrupts) q->avail[0] = AVAIL_NO_INTERRUPT;
    set16(v, QUEUE_ENABLE, 1);
    return true;
}

void virtio_ready(struct virtio *v) {
    set8(v, STATUS, STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK);
}

void virtio_offer(struct virtio_queue *q, uint16_t first) {
    q->avail[2 + q->offered % q->size] = first;
    q->offered++;
}

void virtio_kick(struct virtio_queue *q) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);                /* the chains before the index */
    q->avail[1] = q->offered;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);                /* and that before the bell */
    *q->notify = q->number;
}

uint16_t virtio_waiting(const struct virtio_queue *q) {
    uint16_t used = q->used[1];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);                /* what it wrote came before its index */
    return (uint16_t)(q->offered - used);
}
