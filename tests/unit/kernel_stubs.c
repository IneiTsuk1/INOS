/* What the kernel files under test call, for the host: memory from the
   host's malloc, and one thread. */
#include "unit.h"
#include "heap.h"
#include "string.h"
#include "thread.h"
#include "kernel_stubs.h"

static struct thread me;
uint64_t tsc_per_ms = 1000000;
char stub_printed[4096];
static size_t printed;

struct thread *thread_current(void) { return &me; }
struct thread *process_current(void) { return &me; }
void smp_call_poll(void) { }
void mutex_lock(struct mutex *m) { (void)m; }     /* there is one thread */
void mutex_unlock(struct mutex *m) { (void)m; }

void *kmalloc(size_t size) { return host_malloc(size); }
void kfree(void *p) { host_free(p); }

void serial_putc(char c);
void console_putc(char c);
void serial_putc(char c) {
    if (printed + 1 < sizeof(stub_printed)) stub_printed[printed++] = c;
    stub_printed[printed] = '\0';
}
void console_putc(char c) { (void)c; }

void stub_forget_printed(void) {
    printed = 0;
    stub_printed[0] = '\0';
}
