#include <stddef.h>
#include "usb.h"
#include "heap.h"
#include "keyboard.h"
#include "mouse.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"

/* USB keyboards and mice (item 52), in the "boot protocol": the simple
   fixed report every PC BIOS understands, so no report descriptor has to
   be parsed.
     keyboard: 8 bytes: modifier keys (bits: 0 left Ctrl, 1 left Shift,
               4 right Ctrl, 5 right Shift), a reserved byte, then up to
               6 keys held down, as HID usage codes
     mouse:    3 bytes: buttons, X movement, Y movement (signed)
   A thread asks each one for its next report, every few milliseconds.
   Keys go where PS/2 keys go (keyboard_type), movements where PS/2
   movements go (mouse_move). A USB keyboard does not repeat a held key
   by itself as a PS/2 one does: we repeat it after 500 ms, 30 times a
   second. */

#define HID_CLASS        3
#define HID_BOOT         1
#define HID_KEYBOARD     1
#define HID_MOUSE        2
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B
#define HID_WINDOWS      0x88            /* modifier bits: left and right Windows key */
#define MAX_HID          4
#define POLL_MS          4
#define REPEAT_DELAY_MS  500
#define REPEAT_EVERY_MS  33

struct hid {
    struct usb_device *device;
    struct usb_endpoint *ep;
    int protocol;                       /* HID_KEYBOARD or HID_MOUSE */
    uint16_t report_size;
    bool waiting;                       /* a transfer is out */
    uint8_t keys[6];                    /* keys held in the last report */
    uint8_t modifiers;                  /* and the modifier keys (HID_WINDOWS, ...) */
    int repeat_key;                     /* the last key pressed, while held */
    uint64_t repeat_at;                 /* TSC of its next repeat */
    uint64_t reports;
};

static struct hid hids[MAX_HID];
static int hid_count;

/* HID usage (0x04 ..) to characters, US layout; 0: no character. */
static const char plain[0x39] = {
    [0x04] = 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm',
    'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z',
    '1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
    '\n', 27, '\b', '\t', ' ', '-', '=', '[', ']', '\\', '#', ';', '\'', '`', ',', '.', '/',
};
static const char shifted[0x39] = {
    [0x04] = 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M',
    'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
    '!', '@', '#', '$', '%', '^', '&', '*', '(', ')',
    '\n', 27, '\b', '\t', ' ', '_', '+', '{', '}', '|', '~', ':', '"', '~', '<', '>', '?',
};

static bool caps_lock;

/* The key code (character or KEY_) for a usage, or 0. */
static int key_of(uint8_t usage, uint8_t modifiers) {
    switch (usage) {
    case 0x4F: return KEY_RIGHT;
    case 0x50: return KEY_LEFT;
    case 0x51: return KEY_DOWN;
    case 0x52: return KEY_UP;
    case 0x4A: return KEY_HOME;
    case 0x4D: return KEY_END;
    case 0x4C: return KEY_DELETE;
    case 0x4B: return KEY_PAGE_UP;
    case 0x4E: return KEY_PAGE_DOWN;
    default: break;
    }
    if (usage >= sizeof(plain)) return 0;
    bool shift = modifiers & 0x22, ctrl = modifiers & 0x11;
    char c = shift ? shifted[usage] : plain[usage];
    if (caps_lock && c >= 'a' && c <= 'z') c -= 32;
    else if (caps_lock && c >= 'A' && c <= 'Z') c += 32;
    if (ctrl && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c = CTRL(c);
    return (unsigned char)c;
}

static void keyboard_report(struct hid *h, const uint8_t *r, uint32_t length) {
    if (length < 8) return;
    if (r[2] == 1) return;                       /* "too many keys": keep what we had */
    if ((r[0] & HID_WINDOWS) && !(h->modifiers & HID_WINDOWS)) keyboard_type(KEY_MENU);
    h->modifiers = r[0];
    for (int i = 2; i < 8; i++) {
        uint8_t usage = r[i];
        if (usage == 0) continue;
        bool held = false;
        for (int k = 0; k < 6; k++) held |= h->keys[k] == usage;
        if (held) continue;                      /* not new */
        if (usage == 0x39) {                     /* Caps Lock */
            caps_lock = !caps_lock;
            continue;
        }
        int key = key_of(usage, r[0]);
        if (key == 0) continue;
        keyboard_type(key);
        h->repeat_key = key;
        h->repeat_at = tsc_now() + tsc_per_ms * REPEAT_DELAY_MS;
    }
    /* Stop repeating when no key is held. */
    bool any = false;
    for (int i = 2; i < 8; i++) any |= r[i] != 0;
    if (!any) h->repeat_key = 0;
    memcpy(h->keys, r + 2, 6);
}

static void mouse_report(const uint8_t *r, uint32_t length) {
    if (length < 3) return;
    mouse_move((int8_t)r[1], (int8_t)r[2], r[0] & 7);   /* USB: down is positive, as on screen */
}

static void hid_thread(void *arg) {
    (void)arg;
    for (;;) {
        for (int i = 0; i < hid_count; i++) {
            struct hid *h = &hids[i];
            if (!h->waiting) h->waiting = usb_start(h->ep, h->report_size);
            const void *data;
            uint32_t length;
            if (h->waiting && usb_finished(h->ep, &data, &length)) {
                h->waiting = false;
                h->reports++;
                if (h->protocol == HID_KEYBOARD) keyboard_report(h, data, length);
                else mouse_report(data, length);
            }
            if (h->repeat_key && tsc_now() >= h->repeat_at) {
                keyboard_type(h->repeat_key);
                h->repeat_at = tsc_now() + tsc_per_ms * REPEAT_EVERY_MS;
            }
        }
        thread_sleep(POLL_MS);
    }
}

static bool hid_probe(struct usb_device *d, const struct usb_interface_descriptor *i,
                      const uint8_t *config, uint16_t length) {
    if (i->interface_class != HID_CLASS || i->interface_subclass != HID_BOOT) return false;
    if (i->interface_protocol != HID_KEYBOARD && i->interface_protocol != HID_MOUSE) return false;
    if (hid_count >= MAX_HID) return false;
    /* Its interrupt IN endpoint: the first endpoint after the interface. */
    const struct usb_endpoint_descriptor *e = NULL;
    uint16_t at = (uint16_t)((const uint8_t *)i - config);
    for (at += i->length; at + 2 <= length && config[at] >= 2; at += config[at]) {
        if (config[at + 1] == USB_DESC_INTERFACE) break;
        if (config[at + 1] == USB_DESC_ENDPOINT && at + sizeof(*e) <= length) {
            const struct usb_endpoint_descriptor *c = (const void *)(config + at);
            if ((c->address & USB_ENDPOINT_IN) && (c->attributes & 3) == USB_INTERRUPT) {
                e = c;
                break;
            }
        }
    }
    if (e == NULL) return false;
    uint8_t type = USB_REQ_OUT | USB_REQ_CLASS | USB_REQ_INTERFACE;
    usb_control(d, type, HID_SET_PROTOCOL, 0, i->number, NULL, 0);     /* 0: boot protocol */
    usb_control(d, type, HID_SET_IDLE, 0, i->number, NULL, 0);         /* report changes only */
    struct usb_endpoint *ep = usb_open_endpoint(d, e);
    if (ep == NULL) return false;
    struct hid *h = &hids[hid_count++];
    memset(h, 0, sizeof(*h));
    h->device = d;
    h->ep = ep;
    h->protocol = i->interface_protocol;
    h->report_size = i->interface_protocol == HID_KEYBOARD ? 8 : (e->max_packet < 8 ? e->max_packet : 8);
    kprintf("USB: port %d: %s\n", usb_port(d), h->protocol == HID_KEYBOARD ? "keyboard" : "mouse");
    return true;
}

const struct usb_class_driver usb_hid_driver = { "hid", hid_probe };

void usb_hid_start(void) {
    if (hid_count > 0) thread_create("usbhid", hid_thread, NULL);
}

void usb_hid_list(void) {
    for (int i = 0; i < hid_count; i++) {
        kprintf("  %s on port %d: %lu reports\n", hids[i].protocol == HID_KEYBOARD ? "keyboard" : "mouse",
                usb_port(hids[i].device), hids[i].reports);
    }
}
