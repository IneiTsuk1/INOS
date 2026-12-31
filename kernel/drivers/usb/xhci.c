#include <stddef.h>
#include "usb.h"
#include "driver.h"
#include "dma.h"
#include "heap.h"
#include "memory.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "timer.h"
#include "tsc.h"
#include "inos/errno.h"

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
#define PAGESIZE    0x08    /* bit 0: it can use 4 KiB pages */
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
#define PORT_CONNECT_CHANGE (1u << 17)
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
#define TRB_DISABLE_SLOT 10
#define TRB_ADDRESS     11
#define TRB_CONFIGURE   12
#define TRB_EVALUATE    13
#define TRB_RESET_EP    14
#define TRB_STOP_EP     15
#define TRB_SET_DEQUEUE 16
#define TRB_TRANSFER_EVENT 32
#define TRB_COMMAND_EVENT  33
#define TRB_PORT_EVENT     34

#define TRB_CYCLE   (1u << 0)
#define TRB_TOGGLE  (1u << 1)   /* link TRB: flip the cycle bit */
#define TRB_ISP     (1u << 2)   /* interrupt (an event) on a short packet */
#define TRB_IOC     (1u << 5)   /* an event when done */
#define TRB_IDT     (1u << 6)   /* setup TRB: the data is in the TRB */
#define TRB_TYPE(t) ((uint32_t)(t) << 10)
#define TRB_IN      (1u << 16)  /* data/status stage direction */

#define CODE_SUCCESS 1
#define CODE_STALL   6
#define CODE_NO_SLOTS 9
#define CODE_SHORT   13

#define EP_CONTROL   4
#define EP_BULK_OUT  2
#define EP_INT_OUT   3
#define EP_BULK_IN   6
#define EP_INT_IN    7

#define RING_TRBS    256        /* one page */
#define MAX_SLOTS    32
#define MAX_DEPTH    5          /* hubs one behind the other: the most USB allows */
#define MAX_DRIVERS  8          /* interfaces of one device that have a driver */
#define MAX_PORTS    32
#define MOST_REGISTERS (1u << 20)
#define BULK_BUFFER  65536      /* one TRB can move 64 KiB */
#define TIMEOUT_MS   5000
#define PORT_LOOK_MS 20         /* how often who waits looks if the device is still there */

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

/* The slot context's words for a hub. */
#define SLOT_IS_HUB       (1u << 26)
#define SLOT_PORTS(n)     ((uint32_t)(n) << 24)
#define SLOT_THINK_TIME(n) ((uint32_t)(n) << 16)

struct usb_device {
    int slot, port, speed;      /* port: of `hub` */
    struct usb_device *hub;     /* the hub it is plugged into; NULL: the controller */
    int depth;                  /* how many hubs there are in between */
    int root_port;              /* the controller's port that all this is behind */
    uint32_t route;             /* the port on each hub, 4 bits each, the first one lowest */
    /* A low or full speed device behind a high speed hub: that hub talks to
       it for us (its "transaction translator"). Its slot, and its port. */
    int translator_slot, translator_port;
    int hub_ports, think_time;  /* if it is a hub itself (usb_set_hub) */
    char name[20];              /* "5.2" */
    volatile bool gone;         /* pulled out: nothing waits for it any more */
    bool control_busy;          /* endpoint 0 is in use */
    uint8_t *context;           /* the device context (output) */
    uint64_t context_phys;
    uint8_t *input;             /* an input context, reused */
    uint64_t input_phys;
    struct usb_endpoint ep0;
    struct usb_endpoint *endpoints[32];      /* by DCI */
    struct usb_device_descriptor descriptor;
    const struct usb_class_driver *drivers[MAX_DRIVERS];     /* the class drivers that took it */
    int driver_count;
};

static volatile uint8_t *cap, *op, *runtime;
static uint64_t registers;                   /* how many bytes of them are mapped, from cap */
static struct device_guard *guard;
static volatile bool lost;                   /* the controller was cut off */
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
static uint64_t event_count, error_count;

/* The last command's completion. */
static volatile bool command_done;
static bool command_busy;                    /* a thread waits for one now */
static uint64_t command_at;                  /* its TRB's physical address */
static uint8_t command_code;
static int command_slot;

static volatile bool ports_changed;          /* a port event came */

static const struct usb_class_driver *class_drivers[] = { &usb_hid_driver, &usb_storage_driver, &usb_hub_driver };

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
    return dma_alloc(guard, 1, PAGE_SIZE, phys);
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

/* Did the endpoint's ring have a TRB there? An event says which one it is about. */
static bool in_ring(const struct ring *r, uint64_t at) {
    return at >= r->phys && at < r->phys + (RING_TRBS - 1) * sizeof(struct trb);
}

/* Handle every new event, but no more than the ring holds: a controller that
   goes on writing would keep us here. Called with usb_lock held. */
static void process_events(void) {
    bool any = false;
    for (int seen = 0; seen < RING_TRBS; seen++) {
        struct trb *e = &events[event_index];
        if ((e->control & TRB_CYCLE) != event_cycle) break;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t type = (e->control >> 10) & 0x3F;
        uint8_t code = (uint8_t)(e->status >> 24);
        int slot = (int)(e->control >> 24);
        event_count++;
        if (type == TRB_PORT_EVENT) {
            ports_changed = true;
        } else if (type == TRB_COMMAND_EVENT && e->parameter == command_at) {    /* not a late one */
            command_code = code;
            command_slot = slot;
            command_done = true;
        } else if (type == TRB_TRANSFER_EVENT) {
            struct usb_endpoint *ep = endpoint_of(slot, (int)((e->control >> 16) & 0x1F));
            bool worked = code == CODE_SUCCESS || code == CODE_SHORT;
            if (ep && worked && !in_ring(&ep->ring, e->parameter)) {
                guard_strike(guard, "finished a transfer that nobody started");
            } else if (ep) {
                ep->code = code;
                ep->residual = e->status & 0xFFFFFF;
                ep->done = true;
            }
            if (!worked) error_count++;
        }
        any = true;
        if (++event_index == RING_TRBS) {
            event_index = 0;
            event_cycle ^= 1;
        }
    }
    if (any) rt_write64(ERDP, (events_phys + event_index * sizeof(struct trb)) | ERDP_BUSY);
}

/* `top` was pulled out, and with it everything behind it. usb_lock held. */
static void mark_gone(struct usb_device *top) {
    for (int s = 1; s <= MAX_SLOTS; s++) {
        for (const struct usb_device *up = devices[s]; up; up = up->hub) {
            if (up == top) devices[s]->gone = true;
        }
    }
}

/* Is something in the controller's port that all this is behind, and still the
   same? If not, everything there is gone. usb_lock held. */
static bool root_there(struct usb_device *d) {
    uint32_t v = op32(PORTSC(d->root_port));
    if ((v & PORT_CONNECTED) && !(v & PORT_CONNECT_CHANGE)) return true;
    while (d->hub) d = d->hub;
    mark_gone(d);
    return false;
}

/* Wait (with usb_lock held, giving it up while we yield) until `flag`
   is set by an event. False after 5 seconds, or once `d` (if not NULL) is
   pulled out. */
static bool wait_event(volatile bool *flag, struct usb_device *d) {
    uint64_t until = tsc_now() + tsc_per_ms * TIMEOUT_MS, look = tsc_now() + tsc_per_ms * PORT_LOOK_MS;
    for (uint32_t spins = 0; ; spins++) {
        process_events();
        if (*flag) return true;
        if (lost || (d && d->gone) || tsc_now() > until) return false;
        if (spins < 2000) {
            __asm__ volatile ("pause");
        } else {
            if (d && tsc_now() > look) {        /* nobody need tell that a device is gone */
                if (!root_there(d)) return false;
                look = tsc_now() + tsc_per_ms * PORT_LOOK_MS;
            }
            mutex_unlock(&usb_lock);
            thread_yield();
            mutex_lock(&usb_lock);
        }
    }
}

/* Have something to ourselves for longer than wait_event lets us keep
   usb_lock: the command ring, a device's endpoint 0. usb_lock held. */
static void claim(bool *busy) {
    while (*busy) {
        mutex_unlock(&usb_lock);
        thread_yield();
        mutex_lock(&usb_lock);
    }
    *busy = true;
}

/* Send a command and wait for its completion code (0: none came). */
static uint8_t command(uint64_t parameter, uint32_t control, int *slot_out) {
    if (lost) return 0;
    claim(&command_busy);
    command_done = false;
    command_at = ring_put(&commands, parameter, 0, control);
    ring_doorbell(0, 0);
    uint8_t code = wait_event(&command_done, NULL) ? command_code : 0;
    if (code && slot_out) *slot_out = command_slot;
    command_busy = false;
    return code;
}

static uint8_t slot_command(uint32_t type, uint64_t parameter, int slot, int dci) {
    return command(parameter, TRB_TYPE(type) | (uint32_t)slot << 24 | (uint32_t)dci << 16, NULL);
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

/* A transfer failed (`finished`: the device said so, with ep->code), or
   nothing came for too long. If the device is there: stop or reset the
   endpoint, and move its ring past what failed. usb_lock held. */
static void recover(struct usb_endpoint *ep, bool finished) {
    struct usb_device *d = ep->device;
    if (d->gone) return;
    if (!finished || ep->code != CODE_STALL) {          /* a stall is an answer */
        if (!root_there(d)) return;
        if (d->hub) {                                   /* ask the hub */
            mutex_unlock(&usb_lock);
            bool there = usb_hub_port_steady(d->hub, d->port);
            mutex_lock(&usb_lock);
            if (!there) mark_gone(d);
        }
        if (d->gone) return;
    }
    slot_command(finished ? TRB_RESET_EP : TRB_STOP_EP, 0, d->slot, ep->dci);
    uint64_t next = ep->ring.phys + ep->ring.index * sizeof(struct trb);
    slot_command(TRB_SET_DEQUEUE, next | ep->ring.cycle, d->slot, ep->dci);
}

bool usb_control(struct usb_device *d, uint8_t request_type, uint8_t request, uint16_t value,
                 uint16_t index, void *data, uint16_t length) {
    if (length > PAGE_SIZE) return false;
    struct usb_endpoint *ep = &d->ep0;
    bool in = request_type & USB_REQ_IN;
    mutex_lock(&usb_lock);
    claim(&d->control_busy);
    bool ok = false;
    if (!d->gone) {
        if (in) memset(ep->buffer, 0, length);      /* a short answer: the rest is 0, not the last one's */
        else if (length) memcpy(ep->buffer, data, length);
        uint64_t setup = (uint64_t)request_type | (uint64_t)request << 8 | (uint64_t)value << 16 |
                         (uint64_t)index << 32 | (uint64_t)length << 48;
        uint32_t transfer_type = length == 0 ? 0 : in ? 3 : 2;
        ep->done = false;
        ring_put(&ep->ring, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | transfer_type << 16);
        if (length) ring_put(&ep->ring, ep->buffer_phys, length, TRB_TYPE(TRB_DATA) | (in ? TRB_IN : 0));
        ring_put(&ep->ring, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | (in && length ? 0 : TRB_IN));
        ring_doorbell(d->slot, 1);
        bool finished = wait_event(&ep->done, d);
        ok = finished && (ep->code == CODE_SUCCESS || ep->code == CODE_SHORT);
        if (ok && in && length) memcpy(data, ep->buffer, length);
        if (!ok) recover(ep, finished);
    }
    d->control_busy = false;
    mutex_unlock(&usb_lock);
    return ok;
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
    if (done) *done = 0;
    mutex_lock(&usb_lock);
    if (ep->device->gone) {
        mutex_unlock(&usb_lock);
        return false;
    }
    if (!in) memcpy(ep->buffer, data, length);
    submit(ep, length);
    bool finished = wait_event(&ep->done, ep->device);
    ep->busy = false;
    bool ok = finished && (ep->code == CODE_SUCCESS || ep->code == CODE_SHORT);
    uint32_t moved = ok ? length - (ep->residual <= length ? ep->residual : length) : 0;
    if (ok && in) memcpy(data, ep->buffer, moved);
    if (!ok) recover(ep, finished);
    mutex_unlock(&usb_lock);
    if (done) *done = moved;
    return ok;
}

bool usb_start(struct usb_endpoint *ep, uint32_t length) {
    if (length > ep->buffer_size) return false;
    mutex_lock(&usb_lock);
    bool there = !ep->device->gone;
    if (there) submit(ep, length);
    mutex_unlock(&usb_lock);
    return there;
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
        if (!ok) recover(ep, true);
    }
    mutex_unlock(&usb_lock);
    return finished;
}

/* Look at every completion the controller reported (the HID thread
   calls this). */
static void usb_poll(void) {
    mutex_lock(&usb_lock);
    process_events();
    mutex_unlock(&usb_lock);
}

static void free_endpoint(struct usb_endpoint *ep) {
    if (ep->ring.trbs) dma_free(guard, ep->ring.phys, 1);
    if (ep->buffer) dma_free(guard, ep->buffer_phys, ep->buffer_size / PAGE_SIZE);
}

/* The input slot context: the slot as the controller has it, but with room
   for endpoints up to `dci`, and with what makes it a hub. */
static void fill_slot(struct usb_device *d, int dci) {
    uint32_t *slot = input_ctx(d, 1);
    memcpy(slot, d->context, ctx_size);
    uint32_t entries = (slot[0] >> 27) & 0x1F;
    if ((uint32_t)dci > entries) entries = (uint32_t)dci;
    slot[0] = (slot[0] & ~(0x1Fu << 27)) | entries << 27;
    if (d->hub_ports) {
        slot[0] |= SLOT_IS_HUB;
        slot[1] = (slot[1] & 0x00FFFFFFu) | SLOT_PORTS(d->hub_ports);
        if (d->speed == USB_HIGH) slot[2] = (slot[2] & ~SLOT_THINK_TIME(3)) | SLOT_THINK_TIME(d->think_time);
    }
    slot[3] = 0;                                                 /* state: the controller's */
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
    if (ep->max_packet == 0) {                          /* it could not send or take anything */
        kfree(ep);
        return NULL;
    }
    if (kind == USB_BULK) {
        ep->buffer = dma_alloc(guard, BULK_BUFFER / PAGE_SIZE, BULK_BUFFER, &ep->buffer_phys);  /* no 64 KiB crossing */
        ep->buffer_size = BULK_BUFFER;
    } else {
        ep->buffer = dma_page(&ep->buffer_phys);
        ep->buffer_size = PAGE_SIZE;
    }
    if (ep->buffer == NULL || d->endpoints[ep->dci] || !ring_init(&ep->ring)) {
        free_endpoint(ep);
        kfree(ep);
        return NULL;
    }

    mutex_lock(&usb_lock);
    clear_input(d);
    uint32_t *control = input_ctx(d, 0);
    control[1] = 1u << 0 | 1u << ep->dci;                        /* slot, and this endpoint */
    fill_slot(d, ep->dci);
    fill_endpoint(input_ctx(d, 1 + ep->dci), ep, kind == USB_INTERRUPT ? interval_of(d, e->interval) : 0);
    uint8_t code = slot_command(TRB_CONFIGURE, d->input_phys, d->slot, 0);
    if (code == CODE_SUCCESS) d->endpoints[ep->dci] = ep;
    mutex_unlock(&usb_lock);
    if (code != CODE_SUCCESS) {
        kprintf("xHCI: slot %d: endpoint %x refused (code %u)\n", d->slot, e->address, code);
        if (code) {                                              /* no answer: it may still use them */
            free_endpoint(ep);
            kfree(ep);
        }
        return NULL;
    }
    return ep;
}

bool usb_restart_endpoint(struct usb_endpoint *ep) {
    struct usb_device *d = ep->device;
    mutex_lock(&usb_lock);
    uint8_t code = 0;
    if (!d->gone && !ep->busy) {
        slot_command(TRB_STOP_EP, 0, d->slot, ep->dci);          /* (it may have stopped) */
        clear_input(d);
        input_ctx(d, 0)[0] = 1u << ep->dci;                      /* drop it, */
        input_ctx(d, 0)[1] = 1u << 0 | 1u << ep->dci;            /* and add it again */
        fill_slot(d, ep->dci);
        uint32_t *c = input_ctx(d, 1 + ep->dci);
        fill_endpoint(c, ep, 0);
        uint64_t next = ep->ring.phys + ep->ring.index * sizeof(struct trb);
        c[2] = (uint32_t)next | ep->ring.cycle;
        c[3] = (uint32_t)(next >> 32);
        code = slot_command(TRB_CONFIGURE, d->input_phys, d->slot, 0);
    }
    mutex_unlock(&usb_lock);
    return code == CODE_SUCCESS;
}

const struct usb_endpoint_descriptor *usb_find_endpoint(const struct usb_interface_descriptor *interface,
                                                        const uint8_t *config, uint16_t config_length,
                                                        int kind, bool in) {
    uint16_t at = (uint16_t)((const uint8_t *)interface - config);
    for (at += interface->length; at + 2 <= config_length && config[at] >= 2; at += config[at]) {
        if (config[at + 1] == USB_DESC_INTERFACE) break;
        if (config[at + 1] != USB_DESC_ENDPOINT || config[at] < sizeof(struct usb_endpoint_descriptor) ||
            at + sizeof(struct usb_endpoint_descriptor) > config_length) continue;
        const struct usb_endpoint_descriptor *e = (const void *)(config + at);
        if ((e->attributes & 3) == kind && !!(e->address & USB_ENDPOINT_IN) == in) return e;
    }
    return NULL;
}

const char *usb_port_name(const struct usb_device *d) {
    return d->name;
}

bool usb_gone(const struct usb_device *d) {
    return d->gone;
}

int usb_depth(const struct usb_device *d) {
    return d->depth;
}

int usb_speed(const struct usb_device *d) {
    return d->speed;
}

void usb_set_hub(struct usb_device *d, int ports, int think_time) {
    d->hub_ports = ports;
    d->think_time = think_time;
}

static const char *usb_speed_name(const struct usb_device *d) {
    switch (d->speed) {
    case USB_FULL: return "full";
    case USB_LOW: return "low";
    case USB_HIGH: return "high";
    case USB_SUPER: return "super";
    default: return "unknown";
    }
}

/* ---- The controller's ports ------------------------------------------------------ */

int usb_root_ports(void) {
    return max_ports;
}

bool usb_root_ports_changed(void) {
    usb_poll();
    return __atomic_exchange_n(&ports_changed, false, __ATOMIC_ACQ_REL);
}

/* The port's register, to write back with something added: most of its bits
   stay as they are, but a 1 in these would do something. */
static uint32_t port_keep(int port) {
    return op32(PORTSC(port)) & ~(PORT_CHANGES | PORT_ENABLED);
}

void usb_root_port_look(int port, struct usb_port_state *out) {
    if (lost) {                                 /* nothing is plugged in */
        *out = (struct usb_port_state){ 0 };
        return;
    }
    uint32_t v = op32(PORTSC(port));
    /* First clear, then read: what changes in between is said again. */
    if (v & PORT_CHANGES) op_write32(PORTSC(port), port_keep(port) | (v & PORT_CHANGES));
    out->changed = v & PORT_CONNECT_CHANGE;
    v = op32(PORTSC(port));
    out->connected = v & PORT_CONNECTED;
    out->enabled = v & PORT_ENABLED;
    out->speed = (int)PORT_SPEED(v);
}

bool usb_root_port_reset(int port) {
    op_write32(PORTSC(port), port_keep(port) | PORT_RESET);
    uint64_t until = tsc_now() + tsc_per_ms * 500;
    while (!(op32(PORTSC(port)) & PORT_RESET_CHANGE)) {
        if (tsc_now() > until) return false;
        thread_sleep(10);
    }
    op_write32(PORTSC(port), port_keep(port) | PORT_RESET_CHANGE);     /* clear the change */
    thread_sleep(10);                                            /* recovery time */
    return op32(PORTSC(port)) & PORT_ENABLED;
}

/* ---- Devices that come and go ------------------------------------------------------ */

/* Give back a device's slot and memory. Nobody uses it any more. */
static void release_device(struct usb_device *d) {
    bool ours = true;                           /* the controller does not touch its memory */
    mutex_lock(&usb_lock);
    if (devices[d->slot] == d) {
        if (d->ep0.dci) slot_command(TRB_STOP_EP, 0, d->slot, 1);
        for (int dci = 2; dci < 32; dci++) {
            if (d->endpoints[dci]) slot_command(TRB_STOP_EP, 0, d->slot, dci);
        }
    }
    ours = slot_command(TRB_DISABLE_SLOT, 0, d->slot, 0) != 0 || lost;
    if (ours) dcbaa[d->slot] = 0;
    devices[d->slot] = NULL;
    mutex_unlock(&usb_lock);
    if (!ours) {
        kprintf("xHCI: slot %d does not stop: its memory stays taken\n", d->slot);
        return;
    }
    for (int dci = 2; dci < 32; dci++) {
        if (d->endpoints[dci] == NULL) continue;
        free_endpoint(d->endpoints[dci]);
        kfree(d->endpoints[dci]);
    }
    free_endpoint(&d->ep0);
    if (d->context) dma_free(guard, d->context_phys, 1);
    if (d->input) dma_free(guard, d->input_phys, 1);
    kfree(d);
}

/* "5" for port 5 of the controller, "5.2" for port 2 of the hub there. */
static void name_device(struct usb_device *d) {
    char digits[4];
    size_t n = 0, at = 0;
    if (d->hub) {
        at = strlen(d->hub->name);
        memcpy(d->name, d->hub->name, at);
        d->name[at++] = '.';
    }
    for (int v = d->port; v > 0 && n < sizeof(digits); v /= 10) digits[n++] = (char)('0' + v % 10);
    while (n > 0 && at < sizeof(d->name) - 1) d->name[at++] = digits[--n];
    d->name[at] = '\0';
}

/* Where it is, for the controller to find the way (xHCI 4.3.3 and 8.9). */
static void set_place(struct usb_device *d, struct usb_device *hub, int port, int speed) {
    d->hub = hub;
    d->port = d->root_port = port;
    d->speed = speed;
    if (hub) {
        d->depth = hub->depth + 1;
        d->root_port = hub->root_port;
        d->route = hub->route | (uint32_t)(port < 15 ? port : 15) << (4 * hub->depth);
        if (speed == USB_LOW || speed == USB_FULL) {
            bool here = hub->speed == USB_HIGH;
            d->translator_slot = here ? hub->slot : hub->translator_slot;
            d->translator_port = here ? port : hub->translator_port;
        }
    }
    name_device(d);
}

/* Give the device a slot and an address, and read its descriptor. NULL
   if it did not answer. */
static struct usb_device *address_device(struct usb_device *hub, int port, int speed) {
    int slot = 0;
    mutex_lock(&usb_lock);
    uint8_t code = command(0, TRB_TYPE(TRB_ENABLE_SLOT), &slot);
    mutex_unlock(&usb_lock);
    if (code != CODE_SUCCESS || slot < 1 || slot > max_slots) {
        if (code == CODE_NO_SLOTS) kprintf("xHCI: there are too many devices\n");
        return NULL;
    }
    if (devices[slot]) {                        /* only this thread changes these */
        guard_strike(guard, "gave out a slot that is in use");
        return NULL;
    }
    struct usb_device *d = zalloc(sizeof(*d));
    if (d == NULL) {
        mutex_lock(&usb_lock);
        slot_command(TRB_DISABLE_SLOT, 0, slot, 0);
        mutex_unlock(&usb_lock);
        return NULL;
    }
    d->slot = slot;
    set_place(d, hub, port, speed);
    d->context = dma_page(&d->context_phys);
    d->input = dma_page(&d->input_phys);
    d->ep0.buffer = dma_page(&d->ep0.buffer_phys);
    if (d->context == NULL || d->input == NULL || d->ep0.buffer == NULL || !ring_init(&d->ep0.ring)) goto fail;
    d->ep0.device = d;
    d->ep0.dci = 1;
    d->ep0.type = EP_CONTROL;
    d->ep0.buffer_size = PAGE_SIZE;
    d->ep0.max_packet = speed >= USB_SUPER ? 512 : speed == USB_HIGH ? 64 : 8;

    mutex_lock(&usb_lock);
    devices[slot] = d;
    dcbaa[slot] = d->context_phys;
    clear_input(d);
    input_ctx(d, 0)[1] = 1u << 0 | 1u << 1;                      /* add: slot, endpoint 0 */
    uint32_t *s = input_ctx(d, 1);
    s[0] = d->route | (uint32_t)speed << 20 | 1u << 27;          /* one context entry */
    s[1] = (uint32_t)d->root_port << 16;
    s[2] = (uint32_t)d->translator_slot | (uint32_t)d->translator_port << 8;
    fill_endpoint(input_ctx(d, 2), &d->ep0, 0);
    code = slot_command(TRB_ADDRESS, d->input_phys, slot, 0);
    mutex_unlock(&usb_lock);
    if (code != CODE_SUCCESS) {
        kprintf("xHCI: port %s: no address (code %u)\n", d->name, code);
        goto fail;
    }
    thread_sleep(2);                                             /* USB gives it 2 ms to get used to it */

    /* The first 8 bytes say how big endpoint 0's packets really are. */
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, &d->descriptor, 8)) goto fail;
    uint8_t size = d->descriptor.max_packet0;
    bool right = speed >= USB_SUPER ? size == 9 : speed == USB_HIGH ? size == 64 : speed == USB_LOW ? size == 8 :
                 size == 8 || size == 16 || size == 32 || size == 64;
    if (!right) {
        kprintf("USB: port %s: packets of a size there is not (%u)\n", d->name, size);
        goto fail;
    }
    uint16_t mps = speed >= USB_SUPER ? 512 : size;
    if (mps != d->ep0.max_packet) {
        d->ep0.max_packet = mps;
        mutex_lock(&usb_lock);
        clear_input(d);
        input_ctx(d, 0)[1] = 1u << 1;                            /* only endpoint 0 changes */
        memcpy(input_ctx(d, 2), d->context + ctx_size, ctx_size);
        input_ctx(d, 2)[1] = (input_ctx(d, 2)[1] & 0xFFFF) | (uint32_t)mps << 16;
        slot_command(TRB_EVALUATE, d->input_phys, slot, 0);
        mutex_unlock(&usb_lock);
    }
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_DEVICE << 8, 0, &d->descriptor,
                     sizeof(d->descriptor))) goto fail;
    return d;

fail:
    release_device(d);
    return NULL;
}

/* Read the first configuration, select it, and offer its interfaces. */
static void configure(struct usb_device *d) {
    struct usb_config_descriptor head;
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_CONFIG << 8, 0, &head, sizeof(head))) return;
    uint16_t total = head.total_length > PAGE_SIZE ? PAGE_SIZE : head.total_length;
    if (total < sizeof(head)) {
        kprintf("USB: port %s: no configuration\n", d->name);
        return;
    }
    uint8_t *config = kmalloc(total);
    if (config == NULL) return;
    if (!usb_control(d, USB_REQ_IN, USB_GET_DESCRIPTOR, USB_DESC_CONFIG << 8, 0, config, total) ||
        !usb_control(d, USB_REQ_OUT, USB_SET_CONFIGURATION, head.value, 0, NULL, 0)) {
        kfree(config);
        return;
    }
    for (uint16_t at = 0; at + 2 <= total && config[at] >= 2; at += config[at]) {
        if (config[at + 1] != USB_DESC_INTERFACE || config[at] < sizeof(struct usb_interface_descriptor) ||
            at + sizeof(struct usb_interface_descriptor) > total) continue;
        const struct usb_interface_descriptor *i = (const void *)(config + at);
        if (i->alternate != 0) continue;
        for (size_t k = 0; k < sizeof(class_drivers) / sizeof(class_drivers[0]); k++) {
            if (d->driver_count < MAX_DRIVERS && class_drivers[k]->probe(d, i, config, total)) {
                d->drivers[d->driver_count++] = class_drivers[k];
                break;
            }
        }
    }
    kfree(config);                              /* the drivers copied what they need */
}

struct usb_device *usb_attach(struct usb_device *hub, int port, int speed) {
    if (hub && hub->depth >= MAX_DEPTH) {
        kprintf("USB: port %s.%d: too many hubs one behind the other\n", hub->name, port);
        return NULL;
    }
    struct usb_device *d = address_device(hub, port, speed);
    if (d == NULL) return NULL;
    kprintf("USB: port %s: %x:%x, %s speed\n", d->name, d->descriptor.vendor, d->descriptor.product,
            usb_speed_name(d));
    configure(d);
    return d;
}

void usb_detach(struct usb_device *d) {
    mutex_lock(&usb_lock);
    mark_gone(d);
    mutex_unlock(&usb_lock);
    for (int i = 0; i < d->driver_count; i++) d->drivers[i]->removed(d);
    kprintf("USB: port %s: %x:%x was pulled out\n", d->name, d->descriptor.vendor, d->descriptor.product);
    release_device(d);
}

/* Are `length` bytes of registers from `offset` on there? Most offsets are the
   controller's own word. */
static bool have_registers(uint64_t offset, uint64_t length) {
    return offset % 4 == 0 && offset <= registers && length <= registers - offset;
}

/* Older USB controllers, for which there is no driver here. */
#define USB_CLASS     0x0C
#define USB_SUBCLASS  0x03
#define INTERFACE_UHCI 0x00
#define INTERFACE_OHCI 0x10
#define INTERFACE_EHCI 0x20

#define VENDOR_INTEL  0x8086

/* In the configuration space of Intel's xHCI controllers up to 2015, beside an
   EHCI controller: which of the two has each port. The masks say which ports
   can be given to either. */
#define INTEL_PORTS_USB2      0xD0      /* a bit for each USB 2 port: 1: xHCI has it */
#define INTEL_PORTS_USB2_MASK 0xD4
#define INTEL_PORTS_USB3      0xD8      /* 1: the port speaks USB 3 */
#define INTEL_PORTS_USB3_MASK 0xDC

static bool find_usb(uint8_t interface, uint16_t vendor, struct pci_device *out) {
    for (int i = 0; pci_nth(i, out); i++) {
        if (out->class_code == USB_CLASS && out->subclass == USB_SUBCLASS && out->prog_if == interface &&
            (vendor == MATCH_ANY || out->vendor_id == vendor)) return true;
    }
    return false;
}

/* The firmware often leaves all ports with the EHCI controller, and an operating
   system without a driver for xHCI would find them there. We have only that
   one, so take them all. As Linux does it (usb_enable_intel_xhci_ports). */
static void take_ports(void) {
    struct pci_device ehci;
    if (pci.vendor_id != VENDOR_INTEL || !find_usb(INTERFACE_EHCI, VENDOR_INTEL, &ehci)) return;
    uint32_t usb3 = pci_read32(pci.bus, pci.device, pci.function, INTEL_PORTS_USB3_MASK);
    pci_write32(pci.bus, pci.device, pci.function, INTEL_PORTS_USB3, usb3);
    uint32_t usb2 = pci_read32(pci.bus, pci.device, pci.function, INTEL_PORTS_USB2_MASK);
    pci_write32(pci.bus, pci.device, pci.function, INTEL_PORTS_USB2, usb2);
    kprintf("xHCI: took the ports from the EHCI controller (USB 2: %x of %x, USB 3: %x of %x)\n",
            pci_read32(pci.bus, pci.device, pci.function, INTEL_PORTS_USB2), usb2,
            pci_read32(pci.bus, pci.device, pci.function, INTEL_PORTS_USB3), usb3);
}

/* Hand the controller over from the firmware (USB legacy support). */
static void take_ownership(uint32_t hccparams1) {
    uint32_t offset = (hccparams1 >> 16) * 4;
    while (offset && have_registers(offset, 8)) {
        volatile uint32_t *c = (volatile uint32_t *)(cap + offset);
        if ((*c & 0xFF) == 1) {                          /* USB legacy support */
            *c |= 1u << 24;                              /* "the OS wants it" */
            for (int i = 0; i < 100 && (*c & (1u << 16)); i++) timer_sleep(10);   /* BIOS lets go */
            if (*c & (1u << 16)) {
                kprintf("xHCI: the firmware does not let go; taking it anyway\n");
                *c &= ~(1u << 16);
            }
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
    take_ports();
    op_write32(USBCMD, op32(USBCMD) & ~CMD_RUN);
    if (!wait_op(USBSTS, STS_HALTED, STS_HALTED, 100)) return false;
    op_write32(USBCMD, CMD_RESET);
    timer_sleep(1);                             /* Intel's can hang the PC if they are read sooner */
    if (!wait_op(USBCMD, CMD_RESET, 0, 1000) || !wait_op(USBSTS, STS_NOT_READY, 0, 1000)) return false;
    if (!(op32(PAGESIZE) & 1)) return false;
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
        if (array == NULL || scratch > PAGE_SIZE / sizeof(*array)) return false;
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

/* Map its registers, and find the four groups of them. False if one is not
   where registers are. */
static bool find_registers(struct device *device) {
    registers = pci_bar_size(&pci, 0);
    if (registers > MOST_REGISTERS) registers = MOST_REGISTERS;
    cap = device_map_bar(device, 0, 0, registers);
    if (cap == NULL) return false;
    device_enable(device);
    if (!have_registers(0, 0x20)) return false;
    uint32_t params1 = cap32(HCSPARAMS1);
    int slots = (int)(params1 & 0xFF), ports = (int)(params1 >> 24);
    if (slots > MAX_SLOTS) slots = MAX_SLOTS;
    if (ports > MAX_PORTS) ports = MAX_PORTS;
    uint32_t op_at = *(volatile uint8_t *)(cap + CAPLENGTH);
    uint32_t runtime_at = cap32(RTSOFF) & ~0x1Fu, doorbells_at = cap32(DBOFF) & ~0x3u;
    if (slots == 0 || ports == 0 || !have_registers(op_at, PORTSC(ports + 1)) ||
        !have_registers(runtime_at, ERDP + 8) || !have_registers(doorbells_at, 4 * ((uint64_t)slots + 1))) return false;
    op = cap + op_at;
    runtime = cap + runtime_at;
    doorbells = (volatile uint32_t *)(cap + doorbells_at);
    max_slots = slots;
    max_ports = ports;
    return true;
}

/* The controller was cut off: as if everything had been pulled out. The hub
   thread takes it from there. */
static void controller_lost(struct device *device) {
    (void)device;
    mutex_lock(&usb_lock);
    lost = true;
    op_write32(USBCMD, op32(USBCMD) & ~CMD_RUN);
    for (int s = 1; s <= MAX_SLOTS; s++) if (devices[s]) devices[s]->gone = true;
    ports_changed = true;
    mutex_unlock(&usb_lock);
    kprintf_error("xHCI: going on without USB\n");
}

static int probe(struct device *device) {
    if (guard != NULL) return -ENODEV;                           /* this file knows one controller */
    pci = device->pci;
    guard = device->guard;
    if (!find_registers(device) || !controller_init()) {
        kprintf("xHCI: the controller did not start\n");
        max_ports = 0;                                           /* nobody looks after them */
        if (op) op_write32(USBCMD, op32(USBCMD) & ~CMD_RUN);
        if (op == NULL || wait_op(USBSTS, STS_HALTED, STS_HALTED, 100)) device_quiet(device);
        return -EIO;
    }
    kprintf("xHCI: %d ports, %d slots, %u-byte contexts\n", max_ports, max_slots, ctx_size);
    for (int port = 1; port <= max_ports; port++) {
        if (!(op32(PORTSC(port)) & PORT_POWER)) op_write32(PORTSC(port), PORT_POWER);
    }
    timer_sleep(50);                                             /* let ports see their devices */
    usb_hub_scan();
    return 0;
}

static const struct driver_match matches[] = { MATCH_CLASS(0x0C, 0x03, 0x30), { 0 } };   /* serial bus, USB, xHCI */

const struct driver xhci_driver = {
    .name = "xhci", .class = DRIVER_USB, .needs = DRIVER_REGISTERS | DRIVER_DMA,
    .matches = matches, .probe = probe, .lost = controller_lost,
};

void usb_watch(void) {
    if (max_ports > 0) usb_hub_start();
}

bool usb_look_again(void) {
    if (max_ports == 0) return false;
    usb_hub_scan_changes();
    return true;
}

void usb_say_missing(void) {
    static const struct { uint8_t interface; const char *name; } older[] = {
        { INTERFACE_EHCI, "EHCI" }, { INTERFACE_OHCI, "OHCI" }, { INTERFACE_UHCI, "UHCI" },
    };
    struct pci_device d;
    for (size_t i = 0; i < sizeof(older) / sizeof(older[0]); i++) {
        if (!find_usb(older[i].interface, MATCH_ANY, &d)) continue;
        kprintf_error("USB: this PC shows only an older USB controller (%s), for which there is no driver.\n"
                      "USB: If the firmware's setup screen has a setting for xHCI or USB 3.0, switch it on.\n",
                      older[i].name);
        return;
    }
}

void usb_list(void) {
    if (cap == NULL) {
        kprintf("No xHCI controller.\n");
        return;
    }
    kprintf("xHCI %x:%x at %x:%x.%x: %d ports, %lu events, %lu errors%s\n", pci.vendor_id, pci.device_id,
            pci.bus, pci.device, pci.function, max_ports, event_count, error_count,
            lost ? ", cut off" : "");
    mutex_lock(&usb_lock);                      /* none goes away meanwhile */
    for (int s = 1; s <= MAX_SLOTS; s++) {
        struct usb_device *d = devices[s];
        if (d == NULL) continue;
        kprintf("  port %s: %x:%x, %s speed, class %u", d->name, d->descriptor.vendor,
                d->descriptor.product, usb_speed_name(d), d->descriptor.device_class);
        for (int i = 0; i < d->driver_count; i++) kprintf("%s%s", i ? ", " : "; ", d->drivers[i]->name);
        kprintf("\n");
    }
    mutex_unlock(&usb_lock);
    usb_hub_list();
    usb_hid_list();
    usb_storage_list();
}
