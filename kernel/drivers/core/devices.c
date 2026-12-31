#include <stddef.h>
#include "devices.h"
#include "blockdev.h"
#include "netdev.h"
#include "gfx.h"
#include "keyboard.h"
#include "lock.h"
#include "mouse.h"
#include "poll.h"
#include "print.h"
#include "sound.h"
#include "thread.h"
#include "usb.h"
#include "inos/errno.h"

static struct lock lock;                /* the waiters */
static uint64_t generation = 1;
static struct wait_queue waiters;

void devices_changed(void) {
    lock_acquire(&lock);
    __atomic_add_fetch(&generation, 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&waiters);
    lock_release(&lock);
    poll_notify();
}

uint64_t devices_generation(void) {
    return __atomic_load_n(&generation, __ATOMIC_ACQUIRE);
}

int64_t devices_wait(uint64_t seen, bool nonblock) {
    int64_t error = 0;
    lock_acquire(&lock);
    while (generation == seen && error == 0) {
        if (nonblock) error = -EAGAIN;
        else if (!wait_queue_sleep(&waiters, &lock)) error = -EINTR;
    }
    lock_release(&lock);
    return error;
}

void device_line(const char *class, const char *name, const char *parent, const char *state, bool removable,
                 const char *model) {
    kprintf("%s %s %s %s %s %s\n", class, name, parent ? parent : "-", state, removable ? "removable" : "fixed",
            model && model[0] ? model : "-");
}

static void watch_cable(void *arg) {
    (void)arg;
    bool was = netdev_link_up();
    for (;;) {
        thread_sleep(1000);
        bool now = netdev_link_up();
        if (now != was) devices_changed();
        was = now;
    }
}

void devices_init(void) {
    if (netdev_present()) thread_create("devices", watch_cable, NULL);
}

static void show_disks(void) {
    for (int i = 0; i < blockdev_count(); i++) {
        struct blockdev *d = blockdev_get(i);
        if (d == NULL) continue;                /* it was pulled out */
        uint64_t offset;
        const struct blockdev *whole = blockdev_disk(d, &offset);
        device_line(d->parent ? "partition" : "disk", d->name, d->parent ? d->parent->name : NULL,
                    whole->read_only ? "read-only" : "ready", whole->removable, whole->model);
    }
}

void devices_show(void) {
    int width, height;
    if (gfx_screen_size(&width, &height)) {
        kprintf("display screen - ready fixed %d x %d\n", width, height);
    }
    if (sound_present()) device_line("speaker", "sound0", NULL, "ready", false, sound_name());
    if (sound_can_record()) device_line("microphone", "sound0", NULL, "ready", false, sound_name());
    if (netdev_present()) device_line("network", "net0", NULL, netdev_link_up() ? "ready" : "unplugged", false, netdev_model());
    show_disks();
    if (keyboard_present()) device_line("keyboard", "ps2", NULL, "ready", false, "PS/2 keyboard");
    if (mouse_present()) device_line("mouse", "ps2", NULL, "ready", false, "PS/2 mouse");
    usb_hid_devices();
}
