#include "usercopy.h"
#include "heap.h"
#include "inos/errno.h"
#include "memory.h"
#include "mmap.h"
#include "protect.h"
#include "string.h"
#include "thread.h"
#include "user.h"
#include "vmm.h"

/* Is every byte from `address` to `address + length` user memory?
   Never trust a pointer from a user program: it could point into the
   kernel, or at nothing at all. With `writable`, the kernel is about to
   write there, so the pages must be writable too. */
bool user_buffer_ok(uint64_t address, uint64_t length, bool writable) {
    if (address + length < address) return false;            /* wraps around */
    if (address + length > USER_SPACE_END) return false;     /* kernel half  */
    for (uint64_t page = address & ~0xFFFull; page < address + length; page += 0x1000) {
        /* Not there yet, but promised (demand paging), or copy-on-write
           after fork? Then map or copy it now. */
        if (!vmm_is_user_page(page, writable) && !vm_populate(page, writable)) return false;
    }
    return true;
}

/* Each checks the pointer, then opens the SMAP window just for the copy.
   Anywhere else, a kernel bug that follows a user pointer faults at once. */
/* In a program with threads, another thread could unmap the buffer, or
   fork could make it copy-on-write, between the check and the copy: so
   each holds the memory map (vm_enter) from the check to the end. */
bool copy_from_user(void *to, uint64_t from, uint64_t length) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    bool ok = user_buffer_ok(from, length, false);
    if (ok) {
        user_access_begin();
        memcpy(to, (const void *)from, length);
        user_access_end();
    }
    vm_leave(p, locked);
    return ok;
}

bool copy_to_user(uint64_t to, const void *from, uint64_t length) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);
    bool ok = user_buffer_ok(to, length, true);
    if (ok) {
        user_access_begin();
        memcpy((void *)to, from, length);
        user_access_end();
    }
    vm_leave(p, locked);
    return ok;
}

int64_t copy_string_from_user(char *out, uint64_t address, size_t size) {
    struct thread *p = process_current();
    bool locked = vm_enter(p);                  /* as copy_from_user */
    int64_t result = -ENAMETOOLONG;
    for (size_t i = 0; i < size; i++) {
        uint64_t at = address + i;
        if ((i == 0 || (at & 0xFFF) == 0) && !user_buffer_ok(at, 1, false)) {
            result = -EFAULT;
            break;
        }
        user_access_begin();
        out[i] = *(const char *)at;
        user_access_end();
        if (out[i] == '\0') {
            result = 0;
            break;
        }
    }
    vm_leave(p, locked);
    return result;
}

int64_t copy_in(uint64_t address, uint64_t length, void **out) {
    void *copy = kmalloc(length ? length : 1);
    if (copy == NULL) return -ENOMEM;
    if (!copy_from_user(copy, address, length)) {
        kfree(copy);
        return -EFAULT;
    }
    *out = copy;
    return 0;
}

/* The size that a program says its structure has. */
static int64_t struct_size(uint64_t address, uint32_t first, uint32_t *size) {
    if (!copy_from_user(size, address, sizeof(*size))) return -EFAULT;
    if (*size < first) return -EINVAL;
    return *size > PAGE_SIZE ? -E2BIG : 0;      /* no structure is that big */
}

int64_t copy_struct_from_user(void *to, uint32_t known, uint32_t first, uint64_t from) {
    uint32_t size;
    int64_t error = struct_size(from, first, &size);
    if (error) return error;
    memset(to, 0, known);
    if (!copy_from_user(to, from, size < known ? size : known)) return -EFAULT;
    memcpy(to, &size, sizeof(size));            /* the one we looked at: it may have changed */
    for (uint32_t at = known; at < size; ) {
        uint8_t rest[64];
        uint32_t n = size - at < sizeof(rest) ? size - at : (uint32_t)sizeof(rest);
        if (!copy_from_user(rest, from + at, n)) return -EFAULT;
        for (uint32_t i = 0; i < n; i++) if (rest[i] != 0) return -E2BIG;
        at += n;
    }
    return 0;
}

int64_t copy_struct_to_user(uint64_t to, void *from, uint32_t known, uint32_t first) {
    uint32_t size;
    int64_t error = struct_size(to, first, &size);
    if (error) return error;
    if (size > known) size = known;
    memcpy(from, &size, sizeof(size));
    return copy_to_user(to, from, size) ? 0 : -EFAULT;
}
