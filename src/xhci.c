#include <stddef.h>
#include "usb.h"
#include "heap.h"
#include "memory.h"
#include "mutex.h"
#include "pci.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "tsc.h"

/* ---- How an xHCI controller works -----------------------------------------
   Everything goes through rings of 16-byte "TRBs" in memory:
     the command ring    we ask the controller to do things (give a device
                         a slot, an address, configure its endpoints)
     transfer rings      one per endpoint: the data to move
     the event ring      the controller says what finished
   A ring is a page of TRBs with a "link" TRB at the end pointing back to
   the start. Each TRB has a cycle bit; the producer flips the bit it
   writes each time round, so the consumer can tell new TRBs from old
   ones. We ring a "doorbell" register to say a ring has new TRBs.

   Each device gets a slot, and the controller keeps the slot's state in
   a "device context" (the slot, then one context per endpoint) in memory
   we give it; we describe changes in an "input context" and pass it with
   a command. Endpoints are numbered by "DCI": 1 is endpoint 0, then
   2 x number + 1 for IN, 2 x number for OUT. */

/* Capability registers. */
#define CAPLENGTH   0x00
#define HCIVERSION  0x02
#define HCSPARAMS1  0x04    /* slots 7:0, ports 31:24 */
#define HCSPARAMS2  0x08    /* scratchpad buffers: 25:21 high, 31:27 low */
#define HCCPARAMS1  0x10    /* bit 2: 64-byte contexts; 31:16 extended capabilities */
#define DBOFF       0x14
#define RTSOFF      0x18

/* Operational registers (after CAPLENGTH). */
#define USBCMD      0x00
#define USBSTS      0x04
#define CRCR        0x18
#define DCBAAP      0x30
#define CONFIG      0x38
#define PORTSC(n)   (0x400 + 0x10 * ((n) - 1))

#define CMD_RUN     (1u << 0)
#define CMD_RESET   (1u << 1)
#define STS_HALTED  (1u << 0)
#define STS_NOT_READY (1u << 11)

#define PORT_CONNECTED (1u << 0)
#define PORT_ENABLED   (1u << 1)
#define PORT_RESET     (1u << 4)
#define PORT_POWER     (1u << 9)
#define PORT_SPEED(v)  (((v) >> 10) & 0xF)
#define PORT_CHANGES   (0x7Fu << 17)   /* write 1 to clear */
#define PORT_RESET_CHANGE (1u << 21)

/* Interrupter 0, in the runtime registers. */
#define IMAN        0x20
#define ERSTSZ      0x28
#define ERSTBA      0x30
#define ERDP        0x38
#define ERDP_BUSY   (1u << 3)

/* TRB types (bits 15:10 of the control word). */
#define TRB_NORMAL      1
#define TRB_SETUP       2
#define TRB_DATA        3
#define TRB_STATUS      4
#define TRB_LINK        6
#define TRB_ENABLE_SLOT 9
#define TRB_ADDRESS     11
#define TRB_CONFIGURE   12
#define TRB_EVALUATE    13
#define TRB_RESET_EP    14
#define TRB_SET_DEQUEUE 16
#define TRB_TRANSFER_EVENT 32
#define TRB_COMMAND_EVENT  33

#define TRB_CYCLE   (1u << 0)
#define TRB_TOGGLE  (1u << 1)   /* link TRB: flip the cycle bit */
#define TRB_ISP     (1u << 2)   /* interrupt (an event) on a short packet */
#define TRB_IOC     (1u << 5)   /* an event when done */
#define TRB_IDT     (1u << 6)   /* setup TRB: the data is in the TRB */
#define TRB_TYPE(t) ((uint32_t)(t) << 10)
#define TRB_IN      (1u << 16)  /* data/status stage direction */

#define CODE_SUCCESS 1
#define CODE_SHORT   13

#define EP_CONTROL   4
#define EP_BULK_OUT  2
#define EP_INT_OUT   3
#define EP_BULK_IN   6
#define EP_INT_IN    7

#define RING_TRBS    256        /* one page */
#define MAX_SLOTS    16
#define MAX_PORTS    32
#define BULK_BUFFER  65536      /* one TRB can move 64 KiB */
#define TIMEOUT_MS   5000

struct trb {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
};

struct ring {
    struct trb *trbs;
    uint64_t phys;
    uint32_t index;             /* the next TRB we write */
    uint32_t cycle;             /* the cycle bit we write now */
};

struct usb_endpoint {
    struct usb_device *device;
    struct ring ring;
    int dci;
    int type;                   /* EP_ */
    uint16_t max_packet;
    uint8_t *buffer;            /* what the controller reads and writes */
    uint64_t buffer_phys;
    uint32_t buffer_size;
    /* Set by the event handler. */
    volatile bool done;
    uint8_t code;
    uint32_t residual;          /* bytes not moved */
    uint32_t asked;             /* bytes the transfer was for */
    bool busy;
};

struct usb_device {
    int slot, port, speed;
    uint8_t *context;           /* the device context (output) */
    uint64_t context_phys;
    uint8_t *input;             /* an input context, reused */
    uint64_t input_phys;
    struct usb_endpoint ep0;
    struct usb_endpoint *endpoints[32];      /* by DCI */
    struct usb_device_descriptor descriptor;
    const char *drivers[4];                  /* the class drivers that took it */
    int driver_count;
};

static volatile uint8_t *cap, *op, *runtime;
static volatile uint32_t *doorbells;
static struct pci_device pci;
static uint32_t ctx_size;                    /* 32 or 64 bytes */
static int max_ports, max_slots;
static uint64_t *dcbaa;                      /* device context addresses, by slot */
static struct ring commands;
static struct trb *events;
static uint64_t events_phys;
static uint32_t event_index, event_cycle;
static struct mutex usb_lock;                /* rings, events, devices */
static struct usb_device *devices[MAX_SLOTS + 1];
static int device_count;
static uint64_t event_count, error_count;

/* The last command's completion. */
static volatile bool command_done;
static uint8_t command_code;
static int command_slot;

static const struct usb_class_driver *class_drivers[] = { &usb_hid_driver, &usb_storage_driver };

static uint32_t cap32(uint32_t o) { return *(volatile uint32_t *)(cap + o); }
static uint32_t op32(uint32_t o) { return *(volatile uint32_t *)(op + o); }
static void op_write32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(op + o) = v; }
static void op_write64(uint32_t o, uint64_t v) {
    *(volatile uint32_t *)(op + o) = (uint32_t)v;
    *(volatile uint32_t *)(op + o + 4) = (uint32_t)(v >> 32);
}
static void rt_write32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(runtime + o) = v; }
static void rt_write64(uint32_t o, uint64_t v) {
    *(volatile uint32_t *)(runtime + o) = (uint32_t)v;
    *(volatile uint32_t *)(runtime + o + 4) = (uint32_t)(v >> 32);
}

static bool wait_op(uint32_t reg, uint32_t mask, uint32_t want, uint32_t ms) {
    uint64_t until = tsc_now() + tsc_per_ms * ms;
    while ((op32(reg) & mask) != want) {
        if (tsc_now() > until) return false;
        __asm__ volatile ("pause");
    }
    return true;
}

static void *zalloc(size_t size) {
    void *p = kmalloc(size);
    if (p) memset(p, 0, size);
    return p;
}

/* A zeroed page for the controller; NULL if out of memory. */
static void *dma_page(uint64_t *phys) {
    uint64_t p = pmm_alloc_page();
    if (p == 0) return NULL;
    memset(phys_to_virt(p), 0, PAGE_SIZE);
    *phys = p;
    return phys_to_virt(p);
}

static bool ring_init(struct ring *r) {
    r->trbs = dma_page(&r->phys);
    if (r->trbs == NULL) return false;
    r->index = 0;
    r->cycle = 1;
    struct trb *link = &r->trbs[RING_TRBS - 1];     /* back to the start */
    link->parameter = r->phys;
    link->control = TRB_TYPE(TRB_LINK) | TRB_TOGGLE;
    return true;
}

/* Put a TRB on a ring; returns its physical address. The cycle bit is
   written last, so the controller never sees half a TRB. */
static uint64_t ring_put(struct ring *r, uint64_t parameter, uint32_t status, uint32_t control) {
    struct trb *t = &r->trbs[r->index];
    uint64_t at = r->phys + r->index * sizeof(struct trb);
    t->parameter = parameter;
    t->status = status;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    t->control = (control & ~TRB_CYCLE) | r->cycle;
    if (++r->index == RING_TRBS - 1) {               /* at the link: hand it over and wrap */
        struct trb *link = &r->trbs[RING_TRBS - 1];
        link->control = (link->control & ~TRB_CYCLE) | r->cycle;
        r->index = 0;
        r->cycle ^= 1;
    }
    return at;
}

static void ring_doorbell(int slot, uint32_t target) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    doorbells[slot] = target;
}

/* ---- Events ------------------------------------------------------------------ */

static struct usb_endpoint *endpoint_of(int slot, int dci) {
    if (slot < 1 || slot > MAX_SLOTS || devices[slot] == NULL || dci < 1 || dci > 31) return NULL;
    return dci == 1 ? &devices[slot]->ep0 : devices[slot]->endpoints[dci];
}

/* Handle every new event. Called with usb_lock held. */
static void process_events(void) {
    bool any = false;
    for (;;) {
        struct trb *e = &events[event_index];
        if ((e->control & TRB_CYCLE) != event_cycle) break;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t type = (e->control >> 10) & 0x3F;
        uint8_t code = (uint8_t)(e->status >> 24);
        int slot = (int)(e->control >> 24);
        event_count++;
        if (type == TRB_COMMAND_EVENT) {
            command_code = code;
            command_slot = slot;
            command_done = true;
        } else if (type == TRB_TRANSFER_EVENT) {
            struct usb_endpoint *ep = endpoint_of(slot, (int)((e->control >> 16) & 0x1F));
            if (ep) {
                ep->code = code;
                ep->residual = e->status & 0xFFFFFF;
                ep->done = true;
            }
            if (code != CODE_SUCCESS && code != CODE_SHORT) error_count++;
        }
        any = true;
        if (++event_index == RING_TRBS) {
            event_index = 0;
            event_cycle ^= 1;
        }
    }
    if (any) rt_write64(ERDP, (events_phys + event_index * sizeof(struct trb)) | ERDP_BUSY);
}

/* Wait (with usb_lock held, giving it up while we yield) until `flag`
   is set by an event. */
static bool wait_event(volatile bool *flag) {
    uint64_t until = tsc_now() + tsc_per_ms * TIMEOUT_MS;
    for (uint32_t spins = 0; ; spins++) {
        process_events();
        if (*flag) return true;
        if (tsc_now() > until) return false;
        if (spins < 2000) {
            __asm__ volatile ("pause");
        } else {
            mutex_unlock(&usb_lock);
            thread_yield();
            mutex_lock(&usb_lock);
        }
    }
}

/* Send a command and wait for its completion code. */
static uint8_t command(uint64_t parameter, uint32_t control, int *slot_out) {
    command_done = false;
    ring_put(&commands, parameter, 0, control);
    ring_doorbell(0, 0);
    if (!wait_event(&command_done)) return 0;
    if (slot_out) *slot_out = command_slot;
    return command_code;
}

/* ---- Contexts ----------------------------------------------------------------- */

static uint32_t *input_ctx(struct usb_device *d, int index) {
    return (uint32_t *)(d->input + (size_t)index * ctx_size);
}

static void clear_input(struct usb_device *d) {
    memset(d->input, 0, PAGE_SIZE);
}

/* xHCI wants the interval as 2^n x 125 us. Full and low speed devices
   give bInterval in milliseconds, faster ones as 2^(bInterval-1) x 125 us. */
static uint32_t interval_of(const struct usb_device *d, uint8_t interval) {
    if (d->speed >= 3) return interval ? (uint32_t)interval - 1 : 0;
    uint32_t microframes = (uint32_t)interval * 8, n = 0;
    while ((2u << n) <= microframes && n < 10) n++;
    return n < 3 ? 3 : n;
}

static void fill_endpoint(uint32_t *c, struct usb_endpoint *ep, uint32_t interval) {
    memset(c, 0, ctx_size);
    c[0] = interval << 16;
    c[1] = 3u << 1 | (uint32_t)ep->type << 3 | (uint32_t)ep->max_packet << 16;    /* 3 retries */
    c[2] = (uint32_t)ep->ring.phys | ep->ring.cycle;
    c[3] = (uint32_t)(ep->ring.phys >> 32);
    uint32_t average = ep->type == EP_CONTROL ? 8 : ep->type == EP_INT_IN ? ep->max_packet : 3072;
    c[4] = average | (ep->type == EP_INT_IN || ep->type == EP_INT_OUT ? (uint32_t)ep->max_packet << 16 : 0);
}

/* ---- Transfers ------------------------------------------------------------------ */

bool usb_control(struct usb_device *d, uint8_t request_type, uint8_t request, uint16_t value,
                 uint16_t index, void *data, uint16_t length) {
    if (length > PAGE_SIZE) return false;
    struct usb_endpoint *ep = &d->ep0;
    bool in = request_type & USB_REQ_IN;
    mutex_lock(&usb_lock);
    if (!in && length) memcpy(ep->buffer, data, length);
    uint64_t setup = (uint64_t)request_type | (uint64_t)request << 8 | (uint64_t)value << 16 |
                     (uint64_t)index << 32 | (uint64_t)length << 48;
    uint32_t transfer_type = length == 0 ? 0 : in ? 3 : 2;
    ep->done = false;
    ring_put(&ep->ring, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | transfer_type << 16);
    if (length) ring_put(&ep->ring, ep->buffer_phys, length, TRB_TYPE(TRB_DATA) | (in ? TRB_IN : 0));
    ring_put(&ep->ring, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (in && length ? 0 : TRB_IN));
    ring_doorbell(d->slot, 1);
    bool ok = wait_event(&ep->done) && (ep->code == CODE_SUCCESS || ep->code == CODE_SHORT);
    if (ok && in && length) memcpy(data, ep->buffer, length);
    mutex_unlock(&usb_lock);
    return ok;
}

/* After a stall: reset the endpoint and move its ring past what failed. */
static void recover(struct usb_endpoint *ep) {
    int slot = ep->device->slot;
    command(0, TRB_TYPE(TRB_RESET_EP) | (uint32_t)slot << 24 | (uint32_t)ep->dci << 16, NULL);
    uint64_t next = ep->ring.phys + ep->ring.index * sizeof(struct trb);
    command(next | ep->ring.cycle, TRB_TYPE(TRB_SET_DEQUEUE) | (uint32_t)slot << 24 | (uint32_t)ep->dci << 16, NULL);
}

static void submit(struct usb_endpoint *ep, uint32_t length) {
    ep->done = false;
    ep->asked = length;
    ep->busy = true;
    ring_put(&ep->ring, ep->buffer_phys, length, TRB_TYPE(TRB_NORMAL) | TRB_IOC | TRB_ISP);
    ring_doorbell(ep->device->slot, (uint32_t)ep->dci);
}

bool usb_transfer(struct usb_endpoint *ep, void *data, uint32_t length, uint32_t *done) {
    if (length > ep->buffer_size) return false;
    bool in = ep->dci & 1;
    mutex_lock(&usb_lock);
    if (!in) memcpy(ep->buffer, data, length);
    submit(ep, length);
    bool finished = wait_event(&ep->done);
    ep->busy = false;
    bool ok = finished && (ep->code == CODE_SUCCESS || ep->code == CODE_SHORT);
    uint32_t moved = ok ? length - (ep->residual <= length ? ep->residual : length) : 0;
    if (ok && in) memcpy(data, ep->buffer, moved);
    if (!ok) recover(ep);
    mutex_unlock(&usb_lock);
    if (done) *done = moved;
    return ok;
}

bool usb_start(struct usb_endpoint *ep, uint32_t length) {
    if (length > ep->buffer_size) return false;
    mutex_lock(&usb_lock);
    submit(ep, length);
    mutex_unlock(&usb_lock);
    return true;
}

bool usb_finished(struct usb_endpoint *ep, const void **data, uint32_t *done) {
    mutex_lock(&usb_lock);
    process_events();
    bool finished = ep->busy && ep->done;
    if (finished) {
        ep->busy = false;
        bool ok = ep->code == CODE_SUCCESS || ep->code == CODE_SHORT;
        *done = ok ? ep->asked - (ep->residual <= ep->asked ? ep->residual : ep->asked) : 0;
        *data = ep->buffer;
        if (!ok) recover(ep);
    }
    mutex_unlock(&usb_lock);
    return finished;
}

void usb_poll(void) {
    mutex_lock(&usb_lock);
    process_events();
    mutex_unlock(&usb_lock);
}

struct usb_endpoint *usb_open_endpoint(struct usb_device *d, const struct usb_endpoint_descriptor *e) {
    int number = e->address & 0xF;
    bool in = e->address & USB_ENDPOINT_IN;
    int kind = e->attributes & 3;
    if (number == 0 || (kind != USB_BULK && kind != USB_INTERRUPT)) return NULL;
    struct usb_endpoint *ep = zalloc(sizeof(*ep));
    if (ep == NULL) return NULL;
    ep->device = d;
    ep->dci = number * 2 + (in ? 1 : 0);
    ep->type = kind == USB_BULK ? (in ? EP_BULK_IN : EP_BULK_OUT) : (in ? EP_INT_IN : EP_INT_OUT);
    ep->max_packet = e->max_packet & 0x7FF;
    if (kind == USB_BULK) {
        ep->buffer_phys = pmm_alloc_contiguous(BULK_BUFFER / PAGE_SIZE, BULK_BUFFER);  /* no 64 KiB crossing */
        ep->buffer_size = BULK_BUFFER;
    } else {
        ep->buffer_phys = pmm_alloc_page();
        ep->buffer_size = PAGE_SIZE;
    }
    if (ep->buffer_phys == 0 || !ring_init(&ep->ring)) {
        kfree(ep);
        return NULL;
    }
    ep->buffer = phys_to_virt(ep->buffer_phys);

    mutex_lock(&usb_lock);
    clear_input(d);
    uint32_t *control = input_ctx(d, 0);
    control[1] = 1u << 0 | 1u << ep->dci;                        /* slot, and this endpoint */
    uint32_t *slot = input_ctx(d, 1);
    memcpy(slot, d->context, ctx_size);                          /* the slot as it is ... */
    uint32_t entries = (slot[0] >> 27) & 0x1F;
    if ((uint32_t)ep->dci > entries) entries = (uint32_t)ep->dci;
    slot[0] = (slot[0] & ~(0x1Fu << 27)) | entries << 27;        /* ... with room for this one */
    slot[3] = 0;                                                 /* state: the controller's */
    fill_endpoint(input_ctx(d, 1 + ep->dci), ep, kind == USB_INTERRUPT ? interval_of(d, e->interval) : 0);
    uint8_t code = command(d->input_phys, TRB_TYPE(TRB_CONFIGURE) | (uint32_t)d->slot << 24, NULL);
    if (code == CODE_SUCCESS) d->endpoints[ep->dci] = ep;
    mutex_unlock(&usb_lock);
    if (code != CODE_SUCCESS) {
        kprintf("xHCI: slot %d: endpoint %x refused (code %u)\n", d->slot, e->address, code);
        return NULL;                                             /* its pages stay: rare */
    }
    return ep;
}

int usb_port(const struct usb_device *d) {
    return d->port;
}

const char *usb_speed_name(const struct usb_device *d) {
    switch (d->speed) {
    case 1: return "full";
    case 2: return "low";
    case 3: return "high";
    case 4: return "super";
    default: return "unknown";
    }
}

/* ---- Finding devices ------------------------------------------------------------- */

static bool port_reset(int port) {
    uint32_t v = op32(PORTSC(port));
    if (!(v & PORT_POWER)) {
        op_write32(PORTSC(port), PORT_POWER);
        timer_sleep(20);
    }
    v = op32(PORTSC(port)) & ~(PORT_CHANGES | PORT_ENABLED);   /* keep it; touch nothing else */
    op_write32(PORTSC(port), v | PORT_RESET);
    uint64_t until = timer_ticks() + 50;                         /* 500 ms */
    while (!(op32(PORTSC(port)) & PORT_RESET_CHANGE)) {
        if (timer_ticks() > until) return false;
        timer_sleep(1);
    }
    v = op32(PORTSC(port)) & ~(PORT_CHANGES | PORT_ENABLED);
    op_write32(PORTSC(port), v | PORT_RESET_CHANGE);            /* clear the change */
    timer_sleep(10);                                             /* recovery time */
    return (op32(PORTSC(port)) & PORT_ENABLED) != 0;
}

/* Give the device on `port` a slot and an address, and read its
   descriptor. NULL if it did not answer. */
static struct usb_device *address_device(int port) {
    uint32_t portsc = op32(PORTSC(port));
    int speed = (int)PORT_SPEED(portsc);
    int slot = 0;
    mutex_lock(&usb_lock);
    uint8_t code = command(0, TRB_TYPE(TRB_ENABLE_SLOT), &slot);
    mutex_unlock(&usb_lock);
    if (code != CODE_SUCCESS || slot < 1 || slot > MAX_SLOTS) return NULL;

    struct usb_device *d = zalloc(sizeof(*d));
    if (d == NULL) return NULL;
    d->slot = slot;
    d->port = port;
    d->speed = speed;
    d->context = dma_page(&d->context_phys);
    d->input = dma_page(&d->input_phys);
    d->ep0.buffer = dma_page(&d->ep0.buffer_phys);
    if (d->context == NULL || d->input == NULL || d->ep0.buffer == NULL || !ring_init(&d->ep0.ring)) return NULL;
    d->ep0.device = d;
    d->ep0.dci = 1;
    d->ep0.type = EP_CONTROL;
    d->ep0.buffer_size = PAGE_SIZE;
    d->ep0.max_packet = speed == 4 ? 512 : speed == 3 ? 64 : 8;

    mutex_lock(&usb_lock);
    devices[slot] = d;
    dcbaa[slot] = d->context_phys;
    clear_input(d);
    input_ctx(d, 0)[1] = 1u << 0 | 1u << 1;                      /* add: slot, endpoint 0 */
    uint32_t *s = input_ctx(d, 1);
    s[0] = (uint32_t)speed << 20 | 1u << 27;                     /* one context entry */
    s[1] = (uint32_t)port << 16;                                 /* its root hub port */
    fill_endpoint(input_ctx(d, 2), &d->ep0, 0);
    code = command(d->input_phys, TRB_TYPE(TRB_ADDRESS) | (uint32_t)slot << 24, NULL);
    mutex_unlock(&usb_lock);
    if (code != CODE_SUCCESS) {
        kprintf("xHCI: port %d: no address (code %u)\n", port, code);
        return NULL;
    }

    /* The first 8 bytes say how big endpoint 0's packets really are. */
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, &d->descriptor, 8)) {
        return NULL;
    }
    uint16_t mps = speed == 4 ? (uint16_t)(1u << d->descriptor.max_packet0) : d->descriptor.max_packet0;
    if (mps != d->ep0.max_packet && mps >= 8) {
        d->ep0.max_packet = mps;
        mutex_lock(&usb_lock);
        clear_input(d);
        input_ctx(d, 0)[1] = 1u << 1;                            /* only endpoint 0 changes */
        memcpy(input_ctx(d, 2), d->context + ctx_size, ctx_size);
        input_ctx(d, 2)[1] = (input_ctx(d, 2)[1] & 0xFFFF) | (uint32_t)mps << 16;
        command(d->input_phys, TRB_TYPE(TRB_EVALUATE) | (uint32_t)slot << 24, NULL);
        mutex_unlock(&usb_lock);
    }
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, &d->descriptor,
                     sizeof(d->descriptor))) {
        return NULL;
    }
    return d;
}

/* Read the first configuration, select it, and offer its interfaces. */
static void configure(struct usb_device *d) {
    struct usb_config_descriptor head;
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_CONFIG << 8, 0, &head, sizeof(head))) return;
    uint16_t total = head.total_length > PAGE_SIZE ? PAGE_SIZE : head.total_length;
    uint8_t *config = kmalloc(total);
    if (config == NULL) return;
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_CONFIG << 8, 0, config, total) ||
        !usb_control(d, USB_REQ_OUT, USB_SET_CONFIGURATION, head.value, 0, NULL, 0)) {
        kfree(config);
        return;
    }
    for (uint16_t at = 0; at + 2 <= total && config[at] >= 2; at += config[at]) {
        if (config[at + 1] != USB_DESC_INTERFACE || at + sizeof(struct usb_interface_descriptor) > total) continue;
        const struct usb_interface_descriptor *i = (const void *)(config + at);
        if (i->alternate != 0) continue;
        for (size_t k = 0; k < sizeof(class_drivers) / sizeof(class_drivers[0]); k++) {
            if (class_drivers[k]->probe(d, i, config, total)) {
                if (d->driver_count < 4) d->drivers[d->driver_count++] = class_drivers[k]->name;
                break;
            }
        }
    }
    kfree(config);                              /* the drivers copied what they need */
}

/* Hand the controller over from the firmware (USB legacy support). */
static void take_ownership(uint32_t hccparams1) {
    uint32_t offset = (hccparams1 >> 16) * 4;
    while (offset) {
        volatile uint32_t *c = (volatile uint32_t *)(cap + offset);
        if ((*c & 0xFF) == 1) {                          /* USB legacy support */
            *c |= 1u << 24;                              /* "the OS wants it" */
            for (int i = 0; i < 100 && (*c & (1u << 16)); i++) timer_sleep(10);   /* BIOS lets go */
            c[1] = c[1] & 0xE0000000u;                   /* no more SMIs; clear their status */
            return;
        }
        uint32_t next = (*c >> 8) & 0xFF;
        offset = next ? offset + next * 4 : 0;
    }
}

static bool controller_init(void) {
    uint32_t hccparams1 = cap32(HCCPARAMS1);
    take_ownership(hccparams1);
    op_write32(USBCMD, op32(USBCMD) & ~CMD_RUN);
    if (!wait_op(USBSTS, STS_HALTED, STS_HALTED, 100)) return false;
    op_write32(USBCMD, CMD_RESET);
    if (!wait_op(USBCMD, CMD_RESET, 0, 1000) || !wait_op(USBSTS, STS_NOT_READY, 0, 1000)) return false;

    uint32_t params1 = cap32(HCSPARAMS1);
    max_slots = (int)(params1 & 0xFF) < MAX_SLOTS ? (int)(params1 & 0xFF) : MAX_SLOTS;
    max_ports = (int)(params1 >> 24) < MAX_PORTS ? (int)(params1 >> 24) : MAX_PORTS;
    ctx_size = (hccparams1 & (1u << 2)) ? 64 : 32;
    op_write32(CONFIG, (uint32_t)max_slots);

    uint64_t phys;
    dcbaa = dma_page(&phys);
    if (dcbaa == NULL) return false;
    /* Scratchpad: pages the controller may use for itself. */
    uint32_t params2 = cap32(HCSPARAMS2);
    uint32_t scratch = ((params2 >> 21) & 0x1F) << 5 | ((params2 >> 27) & 0x1F);
    if (scratch) {
        uint64_t array_phys;
        uint64_t *array = dma_page(&array_phys);
        if (array == NULL || scratch > PAGE_SIZE / 8) return false;
        for (uint32_t i = 0; i < scratch; i++) {
            if (dma_page(&array[i]) == NULL) return false;
        }
        dcbaa[0] = array_phys;
    }
    op_write64(DCBAAP, phys);

    if (!ring_init(&commands)) return false;
    op_write64(CRCR, commands.phys | 1);                         /* the ring cycle state starts at 1 */

    events = dma_page(&events_phys);
    uint64_t erst_phys;
    uint64_t *erst = dma_page(&erst_phys);                       /* one segment */
    if (events == NULL || erst == NULL) return false;
    erst[0] = events_phys;
    erst[1] = RING_TRBS;
    event_index = 0;
    event_cycle = 1;
    rt_write32(ERSTSZ, 1);
    rt_write64(ERDP, events_phys);
    rt_write64(ERSTBA, erst_phys);
    rt_write32(IMAN, 0);                                         /* we poll: no interrupt */

    op_write32(USBCMD, CMD_RUN);
    return wait_op(USBSTS, STS_HALTED, 0, 100);
}

int usb_init(void) {
    if (!pci_find_nth(0x0C, 0x03, 0x30, 0, &pci)) return 0;     /* serial bus, USB, xHCI */
    uint64_t bar = pci_bar_address(&pci, 0);
    if (bar == 0) return 0;
    pci_enable(&pci);
    cap = pci_map_mmio(bar, 0x10000);
    if (cap == NULL) return 0;
    op = cap + *(volatile uint8_t *)(cap + CAPLENGTH);
    runtime = cap + (cap32(RTSOFF) & ~0x1Fu);
    doorbells = (volatile uint32_t *)(cap + (cap32(DBOFF) & ~0x3u));
    if (!controller_init()) {
        kprintf("xHCI: the controller did not start\n");
        return 0;
    }
    kprintf("xHCI: %d ports, %d slots, %u-byte contexts\n", max_ports, max_slots, ctx_size);
    timer_sleep(50);                                             /* let ports see their devices */
    for (int port = 1; port <= max_ports; port++) {
        uint32_t v = op32(PORTSC(port));
        if (!(v & PORT_CONNECTED)) continue;
        if (!(v & PORT_ENABLED) && !port_reset(port)) continue;  /* USB 3 ports enable themselves */
        struct usb_device *d = address_device(port);
        if (d == NULL) {
            kprintf("xHCI: port %d: the device did not answer\n", port);
            continue;
        }
        device_count++;
        kprintf("USB: port %d: %x:%x, %s speed\n", port, d->descriptor.vendor, d->descriptor.product,
                usb_speed_name(d));
        configure(d);
    }
    usb_hid_start();
    return device_count;
}

void usb_list(void) {
    if (cap == NULL) {
        kprintf("No xHCI controller.\n");
        return;
    }
    kprintf("xHCI %x:%x at %x:%x.%x: %d ports, %lu events, %lu errors\n", pci.vendor_id, pci.device_id,
            pci.bus, pci.device, pci.function, max_ports, event_count, error_count);
    for (int s = 1; s <= MAX_SLOTS; s++) {
        struct usb_device *d = devices[s];
        if (d == NULL) continue;
        kprintf("  port %d: %x:%x, %s speed, class %u", d->port, d->descriptor.vendor,
                d->descriptor.product, usb_speed_name(d), d->descriptor.device_class);
        for (int i = 0; i < d->driver_count; i++) kprintf("%s%s", i ? ", " : "; ", d->drivers[i]);
        kprintf("\n");
    }
    usb_hid_list();
    usb_storage_list();
}
