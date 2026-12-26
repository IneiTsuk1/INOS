/* The only ways the kernel touches a program's memory (step 39, E1). A
   program's pointer is a uint64_t in the kernel, never a pointer type, so that
   nothing follows one by accident; make check-docs looks for code that does. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* An answer that nobody looks at would let a call go on with what was on the
   kernel's stack. */
#define MUST_CHECK __attribute__((warn_unused_result))

/* Copy to and from the running program's memory. False if any of it is not the
   program's, or not writable for copy_to_user. Each byte is read once: check
   the copy, never the original again, which another thread may have changed. */
MUST_CHECK bool copy_from_user(void *to, uint64_t from, uint64_t length);
MUST_CHECK bool copy_to_user(uint64_t to, const void *from, uint64_t length);

/* Copy a '\0'-terminated string from a program: 0, -EFAULT, or
   -ENAMETOOLONG if it does not fit in `size` bytes. */
MUST_CHECK int64_t copy_string_from_user(char *out, uint64_t address, size_t size);

/* A copy of `length` bytes of the program's memory, from kmalloc: 0, -EFAULT
   or -ENOMEM. kfree it when done. */
MUST_CHECK int64_t copy_in(uint64_t address, uint64_t length, void **out);

/* Would copy_to_user (or, not `writable`, copy_from_user) work there now? For
   a call that takes something away before it can write it out. It may not
   work any more later: the copy's own answer still counts. */
MUST_CHECK bool user_buffer_ok(uint64_t address, uint64_t length, bool writable);

/* A structure that may grow (docs/abi.md): its first field is a uint32_t with the
   size that the program was built with. `known` is its size here, and `first`
   the size it had when it was new.

   From the program: what a smaller one does not have is 0. -EINVAL if it is
   smaller than `first`, -E2BIG if it is bigger than ours and what we do not
   know in it is not 0: the program asks for something that we cannot do. */
MUST_CHECK int64_t copy_struct_from_user(void *to, uint32_t known, uint32_t first, uint64_t from);
/* To the program: as much as both know. Its size field then says how much that
   was. Nothing after the size that it had is touched. */
MUST_CHECK int64_t copy_struct_to_user(uint64_t to, void *from, uint32_t known, uint32_t first);
