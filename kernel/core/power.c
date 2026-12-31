#include <stddef.h>
#include <stdint.h>
#include "power.h"
#include "acpi.h"
#include "gfx.h"
#include "init.h"
#include "storage.h"
#include "suspend.h"
#include "thread.h"
#include "log.h"
#include "print.h"
#include "io.h"

static struct thread *button_thread;   /* waits for the button; never ends */
static bool button_pressed;

/* In the SCI handler: only wake the thread. Syncing disks can sleep. */
static void pressed(void) {
    if (suspend_input("the power button was pressed")) return;
    __atomic_store_n(&button_pressed, true, __ATOMIC_RELEASE);
    thread_unblock(button_thread);
}

static void button_waiter(void *arg) {
    (void)arg;
    /* thread_unblock before thread_block leaves a note, so a press just
       after the check is not lost. */
    while (!__atomic_load_n(&button_pressed, __ATOMIC_ACQUIRE)) thread_block();
    klog(LOG_INFO, "power", "Power button pressed: closing everything and switching off.");
    init_power(false);
    power_off();
    klog(LOG_ERROR, "power", "ACPI did not switch the machine off");
}

bool power_init(void) {
    button_thread = thread_create_paused("powerbtn", button_waiter, NULL);
    if (button_thread == NULL) return false;
    thread_resume(button_thread);
    return acpi_power_button_init(pressed);
}

#define DEBUG_EXIT_PORT 0xF4            /* it exits with (value << 1) | 1 */

void power_end_test(bool passed) {
    outb(DEBUG_EXIT_PORT, passed ? 0 : 1);
}

void power_off(void) {
    storage_sync();                             /* the write-back cache, and clean marks */
    kprintf("Switching off.\n");
    gfx_wait_gone();
    acpi_power_off();
    gfx_going_down(NULL);                       /* still here: show the messages */
}

void power_reboot(void) {
    storage_sync();
    gfx_wait_gone();
    acpi_reset();
    /* Ask the keyboard controller to pulse the CPU's reset line. */
    kprintf("Resetting through the keyboard controller.\n");
    for (int i = 0; i < 100000 && (inb(0x64) & 2); i++) __asm__ volatile ("pause");
    outb(0x64, 0xFE);
    for (int i = 0; i < 10000000; i++) __asm__ volatile ("pause");
    /* Last resort: an interrupt with no IDT is a triple fault, which resets. */
    struct __attribute__((packed)) { uint16_t limit; uint64_t base; } empty = { 0, 0 };
    __asm__ volatile ("lidt %0; int3" : : "m"(empty));
    for (;;) __asm__ volatile ("cli; hlt");
}
