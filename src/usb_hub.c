#include <stddef.h>
#include "usb.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"

/* Hubs, and what is plugged in and pulled out (item 52).

   One thread looks after every port: the controller's own, and those of each
   hub. A port tells that something changed (the controller with an event, a
   hub through its interrupt endpoint), and then the thread looks:
     something new    wait until it sits still, reset the port, and let
                      usb_attach find out what it is
     nothing there,   usb_detach: the class drivers let go of it
     or another one
   A hub is a device itself, and its class driver is here too: what it
   does is only to add its ports to those the thread looks after. So hubs
   behind hubs need nothing more.

   At boot usb_hub_scan does the same once, before the thread runs, so only
   one thread at a time uses `child` and calls usb_attach and usb_detach. */

#define HUB_CLASS         9
#define HUB_DESCRIPTOR    0x29
#define HUB_DESCRIPTOR_SS 0x2A      /* a USB 3 hub's */
#define SET_HUB_DEPTH     12        /* USB 3: which 4 bits of a route are its own */

/* A port's features, and its status and change bits (USB 2.0 11.24.2,
   USB 3.2 10.16.2). What has changed is cleared by feature 16 + its bit,
   but for three of USB 3's. */
#define PORT_FEATURE_RESET 4
#define PORT_FEATURE_POWER 8
#define PORT_FEATURE_CHANGE 16
#define STATUS_CONNECTED  (1u << 0)
#define STATUS_ENABLED    (1u << 1)
#define STATUS_LOW        (1u << 9)     /* USB 2 */
#define STATUS_HIGH       (1u << 10)
#define CHANGE_CONNECT    (1u << 0)
#define CHANGE_RESET      (1u << 4)
#define CHANGE_WARM       (1u << 5)     /* USB 3, a "warm" reset: its feature is 29 */
#define CHANGE_LINK       (1u << 6)     /* 25 */
#define CHANGE_CONFIG     (1u << 7)     /* 26 */

#define MAX_HUBS    16                  /* with the controller, which is hubs[0] */
#define MAX_PORTS   32                  /* the controller; a hub has at most 15 */
#define HUB_PORTS   15
#define LOOK_MS     100
#define STEADY_MS   100                 /* a plug that goes in makes contact several times */
#define PATIENCE_MS 1500
#define TRIES       3

struct hub {
    bool used;
    struct usb_device *device;          /* NULL: the controller */
    struct usb_endpoint *changes;       /* its interrupt endpoint */
    uint32_t report_size;
    bool waiting;                       /* a transfer is out there */
    bool fresh;                         /* no port of it was looked at yet */
    int ports;
    struct usb_device *child[MAX_PORTS + 1];
};

static struct hub hubs[MAX_HUBS];
static struct mutex hubs_lock;          /* for changing `used` and `child`, and usb_hub_list */

/* ---- One port ------------------------------------------------------------------ */

static bool port_feature(struct usb_device *hub, uint8_t request, uint16_t feature, int port) {
    return usb_control(hub, USB_REQ_OUT | USB_REQ_CLASS | USB_REQ_OTHER, request, feature, (uint16_t)port, NULL, 0);
}

static bool port_status(struct usb_device *hub, int port, uint16_t *status, uint16_t *change) {
    uint16_t both[2];
    if (!usb_control(hub, USB_REQ_IN | USB_REQ_CLASS | USB_REQ_OTHER, USB_GET_STATUS, 0, (uint16_t)port,
                     both, sizeof(both))) return false;
    *status = both[0];
    *change = both[1];
    return true;
}

bool usb_hub_port_steady(struct usb_device *hub, int port) {
    uint16_t status, change;
    if (!port_status(hub, port, &status, &change)) return !usb_gone(hub);    /* it does not say */
    return (status & STATUS_CONNECTED) && !(change & CHANGE_CONNECT);
}

static bool look(const struct hub *h, int port, struct usb_port_state *out) {
    if (h->device == NULL) {
        usb_root_port_look(port, out);
        return true;
    }
    uint16_t status, change;
    if (!port_status(h->device, port, &status, &change)) return false;
    bool super = usb_speed(h->device) >= USB_SUPER;
    for (int bit = 0; bit < (super ? 8 : 5); bit++) {
        if (!(change & (1u << bit))) continue;
        uint16_t feature = (uint16_t)(PORT_FEATURE_CHANGE + bit);
        if ((1u << bit) == CHANGE_WARM) feature = 29;
        if ((1u << bit) == CHANGE_LINK) feature = 25;
        if ((1u << bit) == CHANGE_CONFIG) feature = 26;
        port_feature(h->device, USB_CLEAR_FEATURE, feature, port);
    }
    out->changed = change & CHANGE_CONNECT;
    out->connected = status & STATUS_CONNECTED;
    out->enabled = status & STATUS_ENABLED;
    if (super) out->speed = usb_speed(h->device);
    else out->speed = status & STATUS_LOW ? USB_LOW : status & STATUS_HIGH ? USB_HIGH : USB_FULL;
    return true;
}

static bool reset(const struct hub *h, int port) {
    if (h->device == NULL) return usb_root_port_reset(port);
    if (!port_feature(h->device, USB_SET_FEATURE, PORT_FEATURE_RESET, port)) return false;
    uint16_t status = 0, change = 0;
    for (uint64_t until = tsc_now() + tsc_per_ms * 500; !(change & CHANGE_RESET); ) {
        if (tsc_now() > until) return false;
        thread_sleep(10);
        if (!port_status(h->device, port, &status, &change)) return false;
    }
    port_feature(h->device, USB_CLEAR_FEATURE, PORT_FEATURE_CHANGE + 4, port);
    thread_sleep(10);                                   /* recovery time */
    return status & STATUS_ENABLED;
}

/* Wait until what is in the port has been there for STEADY_MS. False if it
   went out again: when it comes back, the port says so. */
static bool settle(const struct hub *h, int port) {
    struct usb_port_state s;
    int steady = 0;
    for (int waited = 0; waited < PATIENCE_MS && steady < STEADY_MS; waited += 20) {
        thread_sleep(20);
        if (!look(h, port, &s)) return false;
        steady = s.connected && !s.changed ? steady + 20 : 0;
    }
    return steady >= STEADY_MS;
}

static void set_child(struct hub *h, int port, struct usb_device *d) {
    mutex_lock(&hubs_lock);
    h->child[port] = d;
    mutex_unlock(&hubs_lock);
}

static void attach(struct hub *h, int port) {
    struct usb_port_state s;
    for (int i = 0; i < TRIES; i++) {
        if (!look(h, port, &s) || !s.connected) return;
        /* A USB 3 port gets ready by itself. */
        if ((!s.enabled || i > 0) && (!reset(h, port) || !look(h, port, &s) || !s.enabled)) continue;
        struct usb_device *d = usb_attach(h->device, port, s.speed);
        if (d) {
            set_child(h, port, d);
            return;
        }
        if (h->device && usb_gone(h->device)) return;
    }
    kprintf("USB: port %s%s%d: the device does not answer\n", h->device ? usb_port_name(h->device) : "",
            h->device ? "." : "", port);
}

static void look_after(struct hub *h, int port, bool fresh) {
    struct usb_port_state s;
    if (!look(h, port, &s)) return;
    struct usb_device *d = h->child[port];
    bool is_new = s.changed || fresh;
    if (d && (!s.connected || !s.enabled || s.changed || usb_gone(d))) {
        set_child(h, port, NULL);
        usb_detach(d);
        is_new = true;
    }
    if (h->child[port] || !s.connected || !is_new) return;
    if (fresh || settle(h, port)) attach(h, port);
}

/* ---- All of them ------------------------------------------------------------------ */

/* Which ports of this hub say that something changed? Bit n: port n. */
static uint32_t changed_ports(struct hub *h) {
    if (h->device == NULL) return usb_root_ports_changed() ? ~0u : 0;
    const void *data;
    uint32_t length, changed = 0;
    if (h->waiting && usb_finished(h->changes, &data, &length)) {
        h->waiting = false;
        memcpy(&changed, data, length < sizeof(changed) ? length : sizeof(changed));
    }
    if (!h->waiting) h->waiting = usb_start(h->changes, h->report_size);
    return changed;
}

/* Look where something changed. True if there may be more to do now: a hub
   was found, whose ports nobody has seen yet. */
static bool scan(void) {
    bool more = false;
    for (int i = 0; i < MAX_HUBS; i++) {
        struct hub *h = &hubs[i];
        if (!h->used) continue;
        bool fresh = h->fresh;
        h->fresh = false;
        uint32_t ports = fresh ? ~0u : changed_ports(h);
        for (int port = 1; port <= h->ports && ports; port++) {
            /* Port 32 of a controller has no bit: look at it with the others. */
            if (port == 32 || (ports & (1u << port))) look_after(h, port, fresh);
        }
    }
    for (int i = 0; i < MAX_HUBS; i++) more = more || (hubs[i].used && hubs[i].fresh);
    return more;
}

void usb_hub_scan(void) {
    hubs[0].ports = usb_root_ports() < MAX_PORTS ? usb_root_ports() : MAX_PORTS;
    hubs[0].fresh = hubs[0].used = true;
    while (scan()) { }
}

void usb_hub_scan_changes(void) {
    while (scan()) { }
}

static void hub_thread(void *arg) {
    (void)arg;
    for (;;) {
        while (scan()) { }
        thread_sleep(LOOK_MS);
    }
}

void usb_hub_start(void) {
    if (thread_create("usbhub", hub_thread, NULL) < 0) kprintf("USB: no memory to look for new devices\n");
}

/* ---- The class driver ------------------------------------------------------------- */

static bool hub_probe(struct usb_device *d, const struct usb_interface_descriptor *i,
                      const uint8_t *config, uint16_t length) {
    if (i->interface_class != HUB_CLASS) return false;
    struct hub *h = NULL;
    for (int n = 1; n < MAX_HUBS && h == NULL; n++) if (!hubs[n].used) h = &hubs[n];
    if (h == NULL) {
        kprintf("USB: port %s: one hub too many\n", usb_port_name(d));
        return false;
    }
    bool super = usb_speed(d) >= USB_SUPER;
    const struct usb_endpoint_descriptor *e = usb_find_endpoint(i, config, length, USB_INTERRUPT, true);
    /* Its descriptor: length, type, ports, characteristics (2 bytes), how long
       power takes in 2 ms steps, and more that we do not need. */
    uint8_t about[8] = { 0 };
    uint16_t type = super ? HUB_DESCRIPTOR_SS : HUB_DESCRIPTOR;
    if (e == NULL || (super && !usb_control(d, USB_REQ_OUT | USB_REQ_CLASS | USB_REQ_DEVICE, SET_HUB_DEPTH,
                                            (uint16_t)usb_depth(d), 0, NULL, 0)) ||
        !usb_control(d, USB_REQ_IN | USB_REQ_CLASS | USB_REQ_DEVICE, USB_GET_DESCRIPTOR, (uint16_t)(type << 8), 0,
                     about, sizeof(about)) || about[2] == 0) {
        kprintf("USB: port %s: a hub that does not say what it has\n", usb_port_name(d));
        return false;
    }
    int ports = about[2] < HUB_PORTS ? about[2] : HUB_PORTS;
    usb_set_hub(d, ports, (about[3] >> 5) & 3);
    struct usb_endpoint *changes = usb_open_endpoint(d, e);
    if (changes == NULL) return false;
    for (int port = 1; port <= ports; port++) port_feature(d, USB_SET_FEATURE, PORT_FEATURE_POWER, port);
    thread_sleep(about[5] * 2u + STEADY_MS);
    kprintf("USB: port %s: hub, %d ports\n", usb_port_name(d), ports);

    mutex_lock(&hubs_lock);
    memset(h, 0, sizeof(*h));
    h->device = d;
    h->changes = changes;
    h->report_size = (uint32_t)about[2] / 8 + 1;        /* a bit for the hub, and one for each port */
    h->ports = ports;
    h->fresh = h->used = true;
    mutex_unlock(&hubs_lock);
    return true;
}

static void hub_removed(struct usb_device *d) {
    for (int i = 1; i < MAX_HUBS; i++) {
        struct hub *h = &hubs[i];
        if (!h->used || h->device != d) continue;
        for (int port = 1; port <= h->ports; port++) {
            struct usb_device *child = h->child[port];
            if (child == NULL) continue;
            set_child(h, port, NULL);
            usb_detach(child);
        }
        mutex_lock(&hubs_lock);
        h->used = false;
        mutex_unlock(&hubs_lock);
    }
}

const struct usb_class_driver usb_hub_driver = { "hub", hub_probe, hub_removed };

void usb_hub_list(void) {
    mutex_lock(&hubs_lock);
    for (int i = 1; i < MAX_HUBS; i++) {
        const struct hub *h = &hubs[i];
        if (!h->used) continue;
        int used = 0;
        for (int port = 1; port <= h->ports; port++) used += h->child[port] != NULL;
        kprintf("  hub on port %s: %d of %d ports in use\n", usb_port_name(h->device), used, h->ports);
    }
    mutex_unlock(&hubs_lock);
}
