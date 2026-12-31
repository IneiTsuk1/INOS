/* See device.h. The lines of /proc/devices are described in kernel/drivers/core/devices.h. */
#include "device.h"
#include "libc.h"
#include "sys/syscall.h"

int devices_list(const char *class, struct device *out, int most) {
    char line[160], removable[12];
    int count = 0;
    FILE *f = fopen("/proc/devices", "re");
    if (f == NULL) return -1;
    while (count < most && fgets(line, sizeof(line), f)) {
        struct device d = { 0 };
        if (sscanf(line, "%11s %23s %23s %11s %11s %47[^\n]", d.class, d.name, d.parent, d.state, removable, d.model) != 6) continue;
        if (class && strcmp(class, d.class) != 0) continue;
        if (strcmp(d.parent, "-") == 0) d.parent[0] = '\0';
        if (strcmp(d.model, "-") == 0) d.model[0] = '\0';
        d.removable = strcmp(removable, "removable") == 0;
        out[count++] = d;
    }
    fclose(f);
    return count;
}

int devices_watch(void) {
    return (int)__syscall_ret(__syscall0(SYS_DEVICE_WATCH));
}

int devices_changed(int watch) {
    uint64_t change;
    ssize_t n;
    do n = read(watch, &change, sizeof(change)); while (n < 0 && errno == EINTR);
    return n == sizeof(change) ? 0 : -1;
}
