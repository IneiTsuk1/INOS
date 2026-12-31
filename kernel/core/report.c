#include <stddef.h>
#include <stdint.h>
#include "report.h"
#include "acpi.h"
#include "blockdev.h"
#include "cmdline.h"
#include "cpu_features.h"
#include "cpupower.h"
#include "devguard.h"
#include "driver.h"
#include "gfx.h"
#include "heap.h"
#include "irq.h"
#include "lapic.h"
#include "log.h"
#include "mouse.h"
#include "pci.h"
#include "print.h"
#include "refclock.h"
#include "serial.h"
#include "sound.h"
#include "storage.h"
#include "tsc.h"
#include "usb.h"
#include "vfs.h"

static void command_line(void) {
    kprintf("%s\n", cmdline_text());
}

/* At the shell, what we print may be logged as well: not that, or it never ends.
   The time is still in TSC counts here. */
static bool from_before(const struct log_record *r, const void *start) {
    return (uint64_t)r->time_ns <= *(const uint64_t *)start;
}

static void messages(void) {
    enum { ROOM = 16 * LOG_RECORD_MAX };
    char *some = kmalloc(ROOM);
    if (some == NULL) {
        kprintf("(no memory to read them)\n");
        return;
    }
    uint64_t from = 1, start = tsc_now();
    bool lost;
    size_t length;
    while ((length = log_collect(some, ROOM, &from, LOG_DEBUG, from_before, &start, &lost)) > 0) {
        if (lost) kprintf("(some are gone already)\n");
        for (size_t at = 0; at < length; ) {
            const struct log_record *r = (const void *)(some + at);
            uint64_t ms = (uint64_t)r->time_ns / 1000000;
            const char *about = r->topic[0] ? r->topic : r->program;
            kprintf("[%4lu.%03lu] %s%s: %s\n", ms / 1000, ms % 1000, r->level >= LOG_WARNING ? "! " : "",
                    about, some + at + r->text_at);
            at += r->size;
        }
    }
    kfree(some);
}

static const struct {
    const char *title;
    void (*print)(void);
} parts[] = {
    { "Command line", command_line },
    { "Processor", cpu_features_list },
    { "Speed", cpupower_show },
    { "Clocks", refclock_list },
    { "Timer", lapic_timer_list },
    { "PCI devices", pci_list_details },
    { "Drivers", driver_list },
    { "Devices in use", guard_list },
    { "Screen", gfx_info },
    { "USB", usb_list },
    { "Disks", blockdev_list },
    { "Sound", sound_list },
    { "Interrupts", irq_list },
    { "Mouse", mouse_show },
    { "ACPI", acpi_events_list },
    { "Devices that the firmware names (not all need be there)", acpi_devices_list },
    { "Serial port", serial_list },
    { "Messages", messages },
};

void report_print(void) {
    kprintf("What inos knows about this PC\n");
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        kprintf("\n---- %s ----\n", parts[i].title);
        parts[i].print();
    }
}

static bool write_file(const char *path, const struct captured *text) {
    struct vfs_node file;
    if (vfs_find(path, &file) ? file.is_directory || !vfs_truncate(&file) : !vfs_create(path, false, &file)) {
        return false;
    }
    return vfs_write(&file, 0, text->data, text->length) == (int64_t)text->length;
}

bool report_save(const char *path) {
    struct captured text = { NULL, 0, 0 };
    struct captured *before = print_into_start(&text);
    report_print();
    print_into_stop(before);
    bool ok = text.data && write_file(path, &text);
    kfree(text.data);
    if (ok) storage_sync();             /* the PC may be switched off just like that */
    else kprintf_error("report: could not write %s\n", path);
    return ok;
}
