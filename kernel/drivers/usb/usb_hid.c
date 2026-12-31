#include <stddef.h>
#include "usb.h"
#include "devices.h"
#include "keyboard.h"
#include "inos/abi.h"
#include "mouse.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "suspend.h"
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
   Keys go where PS/2 keys go (keyboard_event), movements where PS/2
   movements go (mouse_move). A USB keyboard does not repeat a held key
   by itself as a PS/2 one does: we repeat it after 500 ms, 30 times a
   second.

   A keyboard or mouse that is pulled out lets go of what it held, or a key
   would stay down for ever. */

#define HID_CLASS        3
#define HID_BOOT         1
#define HID_KEYBOARD     1
#define HID_MOUSE        2
#define HID_SET_IDLE     0x0A
#define HID_SET_PROTOCOL 0x0B
#define MAX_HID          8
#define POLL_MS          4
#define ASLEEP_POLL_MS   50             /* while the machine sleeps: it only has to notice a key */
#define EMPTY_POLL_MS    100            /* while there is none */
#define MOST_EMPTY       250            /* reports in a row with nothing in them, or that failed */
#define REPEAT_DELAY_MS  500
#define REPEAT_EVERY_MS  33

struct hid {
    struct usb_device *device;          /* NULL: free */
    struct usb_endpoint *ep;
    int protocol;                       /* HID_KEYBOARD or HID_MOUSE */
    uint16_t report_size;
    bool waiting;                       /* a transfer is out */
    uint8_t buttons;                    /* a mouse's, held */
    uint8_t keys[6];                    /* keys held in the last report */
    uint8_t modifiers;                  /* and the modifier keys, a bit each */
    uint8_t repeat_key;                 /* the last key pressed, while held: its usage */
    uint64_t repeat_at;                 /* TSC of its next repeat */
    uint64_t reports;
    int empty;                          /* how many in a row had nothing in them */
};

static struct hid hids[MAX_HID];
static struct mutex hids_lock;          /* the table, and while a device in it is used */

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
    case 0x3B: return KEY_F2;
    case 0x3E: return KEY_F5;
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

static void report_key(const struct hid *h, uint8_t usage, uint8_t state) {
    struct key_event e = { .code = usage, .state = state,
                           .modifiers = keyboard_modifiers(h->modifiers, caps_lock) };
    if (state != INPUT_RELEASED) {
        e.key = usage == 0xE3 || usage == 0xE7 ? KEY_MENU : key_of(usage, h->modifiers);
    }
    keyboard_event(&e);
}

static bool in_report(const uint8_t *keys, uint8_t usage) {
    for (int i = 0; i < 6; i++) if (keys[i] == usage) return true;
    return false;
}

/* A report says which keys are down: what changed since the last one was
   pressed or let go. */
static void keyboard_report(struct hid *h, const uint8_t *r, uint32_t length) {
    if (length < 8) return;
    if (r[2] == 1) return;                       /* "too many keys": keep what we had */
    uint8_t changed = h->modifiers ^ r[0];
    h->modifiers = r[0];
    for (int bit = 0; bit < 8; bit++) {          /* usages 0xE0 to 0xE7 */
        if (changed & (1 << bit)) {
            report_key(h, (uint8_t)(0xE0 + bit), r[0] & (1 << bit) ? INPUT_PRESSED : INPUT_RELEASED);
        }
    }
    uint8_t before[6];
    memcpy(before, h->keys, 6);
    memcpy(h->keys, r + 2, 6);
    for (int i = 0; i < 6; i++) {
        uint8_t usage = before[i];
        if (usage == 0 || in_report(h->keys, usage)) continue;
        report_key(h, usage, INPUT_RELEASED);
        if (h->repeat_key == usage) h->repeat_key = 0;
    }
    for (int i = 0; i < 6; i++) {
        uint8_t usage = h->keys[i];
        if (usage == 0 || in_report(before, usage)) continue;
        if (usage == 0x39) caps_lock = !caps_lock;
        report_key(h, usage, INPUT_PRESSED);
        if (usage == 0x39) continue;
        h->repeat_key = usage;
        h->repeat_at = tsc_now() + tsc_per_ms * REPEAT_DELAY_MS;
    }
}

static void mouse_report(struct hid *h, const uint8_t *r, uint32_t length) {
    if (length < 3) return;
    h->buttons = r[0] & 7;
    /* A fourth byte, where there is one, is the wheel: up is positive. */
    mouse_move((int8_t)r[1], (int8_t)r[2], length > 3 ? -(int8_t)r[3] : 0,
               h->buttons);                      /* USB: down is positive, as on screen */
}

/* It is not used any more: no key stays down, and no button. */
static void let_go(struct hid *h) {
    static const uint8_t nothing[8];
    if (h->protocol == HID_KEYBOARD) keyboard_report(h, nothing, sizeof(nothing));
    else if (h->buttons) mouse_report(h, nothing, 3);
    h->device = NULL;
}

static void hid_thread(void *arg) {
    (void)arg;
    for (;;) {
        bool any = false;
        mutex_lock(&hids_lock);
        for (int i = 0; i < MAX_HID; i++) {
            struct hid *h = &hids[i];
            if (h->device == NULL) continue;
            any = true;
            if (!h->waiting) h->waiting = usb_start(h->ep, h->report_size);
            const void *data;
            uint32_t length;
            if (h->waiting && usb_finished(h->ep, &data, &length)) {
                h->waiting = false;
                h->reports++;
                h->empty = length ? 0 : h->empty + 1;
                if (h->protocol == HID_KEYBOARD) keyboard_report(h, data, length);
                else mouse_report(h, data, length);
            }
            if (h->empty >= MOST_EMPTY) {       /* each failure is work for the controller too */
                kprintf("USB: port %s: sends nothing but failures: not asked again\n", usb_port_name(h->device));
                let_go(h);
                devices_changed();
                continue;
            }
            if (h->repeat_key && tsc_now() >= h->repeat_at) {
                report_key(h, h->repeat_key, INPUT_REPEATED);
                h->repeat_at = tsc_now() + tsc_per_ms * REPEAT_EVERY_MS;
            }
        }
        mutex_unlock(&hids_lock);
        thread_sleep(!any ? EMPTY_POLL_MS : suspend_active() ? ASLEEP_POLL_MS : POLL_MS);
    }
}

static bool hid_probe(struct usb_device *d, const struct usb_interface_descriptor *i,
                      const uint8_t *config, uint16_t length) {
    if (i->interface_class != HID_CLASS || i->interface_subclass != HID_BOOT) return false;
    if (i->interface_protocol != HID_KEYBOARD && i->interface_protocol != HID_MOUSE) return false;
    struct hid *h = NULL;
    for (int n = 0; n < MAX_HID && h == NULL; n++) if (hids[n].device == NULL) h = &hids[n];
    if (h == NULL) return false;
    const struct usb_endpoint_descriptor *e = usb_find_endpoint(i, config, length, USB_INTERRUPT, true);
    if (e == NULL) return false;
    uint8_t type = USB_REQ_OUT | USB_REQ_CLASS | USB_REQ_INTERFACE;
    usb_control(d, type, HID_SET_PROTOCOL, 0, i->number, NULL, 0);     /* 0: boot protocol */
    usb_control(d, type, HID_SET_IDLE, 0, i->number, NULL, 0);         /* report changes only */
    struct usb_endpoint *ep = usb_open_endpoint(d, e);
    if (ep == NULL) return false;
    mutex_lock(&hids_lock);
    memset(h, 0, sizeof(*h));
    h->ep = ep;
    h->protocol = i->interface_protocol;
    h->report_size = i->interface_protocol == HID_KEYBOARD ? 8 : (e->max_packet < 8 ? e->max_packet : 8);
    h->device = d;
    mutex_unlock(&hids_lock);
    static bool started;                /* one thread for all, from the first one on */
    if (!started) started = thread_create("usbhid", hid_thread, NULL) >= 0;
    kprintf("USB: port %s: %s\n", usb_port_name(d), h->protocol == HID_KEYBOARD ? "keyboard" : "mouse");
    devices_changed();
    return true;
}

void usb_hid_devices(void) {
    mutex_lock(&hids_lock);
    for (int i = 0; i < MAX_HID; i++) {
        if (hids[i].device == NULL) continue;
        bool keyboard = hids[i].protocol == HID_KEYBOARD;
        char name[24] = "usb";
        size_t n = strlen(usb_port_name(hids[i].device));
        if (n > sizeof(name) - 4) n = sizeof(name) - 4;
        memcpy(name + 3, usb_port_name(hids[i].device), n);     /* "usb5.2"; the rest is 0 */
        device_line(keyboard ? "keyboard" : "mouse", name, NULL, "ready", true, keyboard ? "USB keyboard" : "USB mouse");
    }
    mutex_unlock(&hids_lock);
}

static void hid_removed(struct usb_device *d) {
    mutex_lock(&hids_lock);
    for (int i = 0; i < MAX_HID; i++) {
        if (hids[i].device == d) let_go(&hids[i]);
    }
    mutex_unlock(&hids_lock);
    devices_changed();
}

const struct usb_class_driver usb_hid_driver = { "hid", hid_probe, hid_removed };

void usb_hid_list(void) {
    mutex_lock(&hids_lock);
    for (int i = 0; i < MAX_HID; i++) {
        if (hids[i].device == NULL) continue;
        kprintf("  %s on port %s: %lu reports\n", hids[i].protocol == HID_KEYBOARD ? "keyboard" : "mouse",
                usb_port_name(hids[i].device), hids[i].reports);
    }
    mutex_unlock(&hids_lock);
}
