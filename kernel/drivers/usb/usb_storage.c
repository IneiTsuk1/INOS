#include <stddef.h>
#include "usb.h"
#include "blockdev.h"
#include "heap.h"
#include "mutex.h"
#include "print.h"
#include "storage.h"
#include "string.h"
#include "thread.h"

/* USB sticks and disks (item 52): the "bulk-only transport". Each
   command is three bulk transfers: a 31-byte command block wrapper
   (CBW) holding a SCSI command, the data (if any) in or out, and a
   13-byte status wrapper (CSW) back. The SCSI commands are the ones
   every disk knows: INQUIRY (who are you), TEST UNIT READY, READ
   CAPACITY (how big), READ(10), WRITE(10), SYNCHRONIZE CACHE. Each
   device becomes a block device ("usb0", ...), and its partitions and
   file systems are found as for any disk.

   A stick can be pulled out while it is used. Then its commands fail at
   once, storage.c unmounts it, and its struct stick waits for the next one:
   it is never freed, because somebody may still know the block device. */

#define MSC_CLASS     8
#define MSC_SCSI      6
#define MSC_BULK_ONLY 0x50
#define MSC_RESET     0xFF          /* class request: bulk-only reset */
#define CBW_SIGNATURE 0x43425355u   /* "USBC" */
#define CSW_SIGNATURE 0x53425355u   /* "USBS" */
#define MAX_STICKS    8
#define MAX_SECTORS   128           /* 64 KiB: one transfer */
#define READY_TRIES   50            /* about 5 seconds */

struct __attribute__((packed)) cbw {
    uint32_t signature, tag, length;
    uint8_t flags, lun, command_length;
    uint8_t command[16];
};

struct __attribute__((packed)) csw {
    uint32_t signature, tag, residue;
    uint8_t status;
};

struct stick {
    struct blockdev dev;
    bool used;                  /* a stick has it, or INOS runs from one that is gone */
    struct usb_device *device;  /* NULL: pulled out. Guarded by `lock` */
    struct usb_endpoint *in, *out;
    uint8_t in_address, out_address, interface;
    uint32_t tag;
    bool no_flush;              /* it does not know SYNCHRONIZE CACHE */
    struct mutex lock;
    uint64_t commands, failures;
};

static struct stick *sticks[MAX_STICKS];    /* made when they are needed, and kept */

/* Did a command fail because the stick is not there? Then the block layer need
   not try again, or complain. s->lock held. */
static bool is_out(struct stick *s) {
    if (s->device && !usb_gone(s->device)) return false;
    s->dev.gone = true;
    return true;
}

static void clear_halt(struct stick *s, uint8_t address) {
    usb_control(s->device, USB_REQ_OUT | USB_REQ_STANDARD | USB_REQ_ENDPOINT, USB_CLEAR_FEATURE,
                USB_FEATURE_HALT, address, NULL, 0);
}

/* Bulk-only "reset recovery": the device forgets the command it was in. */
static void reset_recovery(struct stick *s) {
    usb_control(s->device, USB_REQ_OUT | USB_REQ_CLASS | USB_REQ_INTERFACE, MSC_RESET, 0, s->interface, NULL, 0);
    clear_halt(s, s->in_address);
    clear_halt(s, s->out_address);
    /* The stick now numbers its packets from 0 again: so must the controller. */
    if (is_out(s)) return;
    usb_restart_endpoint(s->in);
    usb_restart_endpoint(s->out);
}

/* One SCSI command, with `length` bytes of data to or from `data`.
   Called with s->lock held. */
static bool scsi(struct stick *s, const uint8_t *command, uint8_t command_length,
                 void *data, uint32_t length, bool in) {
    if (is_out(s)) return false;
    s->commands++;
    struct cbw w;
    memset(&w, 0, sizeof(w));
    w.signature = CBW_SIGNATURE;
    w.tag = ++s->tag;
    w.length = length;
    w.flags = in ? 0x80 : 0;
    w.command_length = command_length;
    memcpy(w.command, command, command_length);
    uint32_t done;
    if (!usb_transfer(s->out, &w, sizeof(w), &done) || done != sizeof(w)) {
        if (!is_out(s)) reset_recovery(s);
        s->failures++;
        return false;
    }
    bool data_ok = true;
    if (length) {
        data_ok = usb_transfer(in ? s->in : s->out, data, length, &done) && done == length;
        if (!data_ok) clear_halt(s, in ? s->in_address : s->out_address);   /* a stall: go on to the status */
    }
    struct csw status;
    bool got = usb_transfer(s->in, &status, sizeof(status), &done);
    if (!got && !is_out(s)) {                                       /* a stall here: clear it and try once more */
        clear_halt(s, s->in_address);
        got = usb_transfer(s->in, &status, sizeof(status), &done);
    }
    if (!got || done != sizeof(status) || status.signature != CSW_SIGNATURE || status.tag != w.tag) {
        if (!is_out(s)) reset_recovery(s);
        s->failures++;
        return false;
    }
    if (status.status != 0 || !data_ok) {
        s->failures++;
        return false;
    }
    return true;
}

static bool rw(struct stick *s, uint8_t op, uint64_t lba, uint32_t count, void *buffer) {
    uint32_t per = s->dev.sector_size / 512;            /* a stick with bigger sectors (item 88) */
    uint32_t bytes = count * 512;
    lba /= per;
    count /= per;
    if (lba > 0xFFFFFFFFull || count == 0 || bytes > MAX_SECTORS * 512) return false;
    uint8_t c[10] = { op, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
                      0, (uint8_t)(count >> 8), (uint8_t)count, 0 };
    mutex_lock(&s->lock);
    bool ok = scsi(s, c, 10, buffer, bytes, op == 0x28);
    mutex_unlock(&s->lock);
    return ok;
}

static bool stick_read(struct blockdev *d, uint64_t lba, uint32_t count, void *buffer) {
    return rw(d->driver, 0x28, lba, count, buffer);               /* READ(10) */
}

static bool stick_write(struct blockdev *d, uint64_t lba, uint32_t count, const void *buffer) {
    return rw(d->driver, 0x2A, lba, count, (void *)buffer);       /* WRITE(10): only read from */
}

/* What was wrong with the last command? The "sense key", and the additional
   code that says more. 0: nothing, or it does not say. */
static uint8_t sense_of(struct stick *s, uint8_t *code) {
    uint8_t c[6] = { 0x03, 0, 0, 0, 18, 0 }, sense[18] = { 0 };   /* REQUEST SENSE */
    *code = 0;
    if (!scsi(s, c, 6, sense, sizeof(sense), true)) return 0;
    *code = sense[12];
    return sense[2] & 0x0F;
}
#define SENSE_ILLEGAL   5       /* it does not know the command */
#define CODE_NO_MEDIUM  0x3A    /* a card reader without a card */

/* Many sticks have no cache, and do not know the command that empties one. What
   they were given to write is written when they say so. */
static bool stick_flush(struct blockdev *d) {
    struct stick *s = d->driver;
    uint8_t c[10] = { 0x35 }, code;                               /* SYNCHRONIZE CACHE(10) */
    mutex_lock(&s->lock);
    bool ok = s->no_flush ? !is_out(s) : scsi(s, c, 10, NULL, 0, false);
    if (!ok && !is_out(s) && sense_of(s, &code) == SENSE_ILLEGAL) ok = s->no_flush = true;
    mutex_unlock(&s->lock);
    return ok;
}

static void stick_reset(struct blockdev *d) {
    struct stick *s = d->driver;
    mutex_lock(&s->lock);
    if (!is_out(s)) reset_recovery(s);
    mutex_unlock(&s->lock);
}

static const struct blockdev_ops stick_ops = {
    .read = stick_read,
    .write = stick_write,
    .flush = stick_flush,
    .reset = stick_reset,
};

/* Copy a space-padded SCSI string, without the padding. */
static size_t copy_trimmed(char *to, const uint8_t *from, size_t n) {
    while (n > 0 && from[n - 1] == ' ') n--;
    memcpy(to, from, n);
    return n;
}

/* Ask who it is, wait until it is ready, and how big it is. */
static bool stick_start(struct stick *s) {
    uint8_t inquiry[36];
    uint8_t c_inquiry[6] = { 0x12, 0, 0, 0, sizeof(inquiry), 0 };
    if (!scsi(s, c_inquiry, 6, inquiry, sizeof(inquiry), true)) return false;
    char model[8 + 1 + 16];
    size_t n = copy_trimmed(model, inquiry + 8, 8);
    model[n++] = ' ';
    n += copy_trimmed(model + n, inquiry + 16, 16);
    blockdev_set_model(&s->dev, model, n);

    /* A fresh device often answers its first commands with "unit
       attention" (it was just reset): ask what is wrong, and try again. A
       disk that has to start turning takes seconds. */
    uint8_t c_ready[6] = { 0x00 }, code = 0;
    bool ready = false;
    for (int i = 0; i < READY_TRIES && !ready && code != CODE_NO_MEDIUM && !is_out(s); i++) {
        ready = scsi(s, c_ready, 6, NULL, 0, false);
        if (ready) break;
        sense_of(s, &code);
        thread_sleep(i < 5 ? 20 : 100);
    }
    if (!ready) return false;

    uint8_t capacity[8];
    uint8_t c_capacity[10] = { 0x25 };                            /* READ CAPACITY(10) */
    if (!scsi(s, c_capacity, 10, capacity, sizeof(capacity), true)) return false;
    uint32_t last = (uint32_t)capacity[0] << 24 | (uint32_t)capacity[1] << 16 | (uint32_t)capacity[2] << 8 | capacity[3];
    uint32_t block = (uint32_t)capacity[4] << 24 | (uint32_t)capacity[5] << 16 | (uint32_t)capacity[6] << 8 | capacity[7];
    return blockdev_set_size(&s->dev, (uint64_t)last + 1, block);
}

static bool storage_probe(struct usb_device *d, const struct usb_interface_descriptor *i,
                          const uint8_t *config, uint16_t length) {
    if (i->interface_class != MSC_CLASS || i->interface_subclass != MSC_SCSI ||
        i->interface_protocol != MSC_BULK_ONLY) return false;
    const struct usb_endpoint_descriptor *in = usb_find_endpoint(i, config, length, USB_BULK, true);
    const struct usb_endpoint_descriptor *out = usb_find_endpoint(i, config, length, USB_BULK, false);
    int number = 0;
    while (number < MAX_STICKS && sticks[number] && sticks[number]->used) number++;
    if (in == NULL || out == NULL || number == MAX_STICKS) return false;
    struct stick *s = sticks[number];
    if (s == NULL) {
        s = kmalloc(sizeof(*s));
        if (s == NULL) return false;
        memset(s, 0, sizeof(*s));
        sticks[number] = s;
    }
    struct usb_endpoint *from = usb_open_endpoint(d, in), *to = usb_open_endpoint(d, out);
    if (from == NULL || to == NULL) return false;       /* they go with the device */
    mutex_lock(&s->lock);
    s->device = d;
    s->in = from;
    s->out = to;
    s->interface = i->number;
    s->in_address = in->address;
    s->out_address = out->address;
    s->commands = s->failures = 0;
    s->no_flush = false;
    mutex_unlock(&s->lock);
    mutex_lock(&s->lock);
    bool started = stick_start(s);
    mutex_unlock(&s->lock);
    if (!started) {
        s->device = NULL;
        kprintf("USB storage on port %s did not get ready\n", usb_port_name(d));
        return false;
    }
    memcpy(s->dev.name, "usb", 3);
    s->dev.name[3] = (char)('0' + number);
    s->dev.max_sectors = MAX_SECTORS;
    s->dev.ops = &stick_ops;
    s->dev.driver = s;
    s->dev.removable = true;
    kprintf("USB: port %s: %s, %s, %lu MiB\n", usb_port_name(d), s->dev.name, s->dev.model, s->dev.sectors / 2048);
    if (!blockdev_add(&s->dev)) {
        s->device = NULL;
        return false;
    }
    s->used = true;
    storage_disk_added(&s->dev);
    return true;
}

static void storage_removed(struct usb_device *d) {
    for (int i = 0; i < MAX_STICKS; i++) {
        struct stick *s = sticks[i];
        if (s == NULL || !s->used || s->device != d) continue;
        bool removed = storage_disk_removed(&s->dev);
        mutex_lock(&s->lock);               /* whoever is in a command is told that it failed */
        s->device = NULL;
        s->in = s->out = NULL;
        mutex_unlock(&s->lock);
        if (removed) s->used = false;
    }
}

const struct usb_class_driver usb_storage_driver = { "storage", storage_probe, storage_removed };

void usb_storage_list(void) {
    for (int i = 0; i < MAX_STICKS; i++) {
        struct stick *s = sticks[i];
        if (s == NULL || !s->used) continue;
        mutex_lock(&s->lock);
        if (s->device) {
            kprintf("  %s on port %s: %lu SCSI commands, %lu failed\n", s->dev.name,
                    usb_port_name(s->device), s->commands, s->failures);
        }
        mutex_unlock(&s->lock);
    }
}
