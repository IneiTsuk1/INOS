#pragma once
#include <stdbool.h>
#include <stdint.h>

struct thread;

/* Demand paging. A program's heap (SYS_MEMORY), its stack and its mmap
   regions are only promises at first: no page is mapped until the
   program touches it. Then the page fault handler finds which region the
   address is in, maps a zeroed page there (or one read from the file a
   region maps) and lets the instruction run again. Memory a program asks
   for and never uses costs nothing.

   fork shares every page of the parent with the child: private writable
   pages become read-only in both (copy-on-write), and the first write
   gets a copy of its own (vm_fault). MAP_SHARED anonymous memory stays
   shared, writable, between the two. */

/* Threads (sys_thread.c): hold process p's memory map while using it.
   vm_enter says whether it took the lock; give that to vm_leave. The
   memory calls below take it themselves. */
bool vm_enter(struct thread *p);
void vm_leave(struct thread *p, bool locked);

/* Is `address` in memory mapped MAP_SHARED? With p's map held. */
bool vm_address_shared(struct thread *p, uint64_t address);

/* A page fault at `address` by the running program: map the page if a
   region promises it, or copy a copy-on-write page that was written.
   `missing`: no page was there, as opposed to one that did not allow it.
   False if not (a real fault: SIGSEGV). */
bool vm_fault(uint64_t address, bool write, bool missing);

/* Copy between `data` and the memory of another program t, or of one that has
   not run yet: how many bytes, up to the first that it does not have. Writes also
   where t may not write itself (its code), in a page of its own, but not to
   memory that it shares. For a debugger: with t's memory taken
   (thread_take_memory). */
uint64_t vm_look(struct thread *t, uint64_t address, void *data, uint64_t length, bool write);

/* The first region of t's memory that ends after `address`, or false: as vm_look. */
struct ptrace_map;
bool vm_describe(struct thread *t, uint64_t address, struct ptrace_map *out);

/* Is `address` in the never-mapped gap just below t's stack? A fault
   there is a stack overflow. */
bool vm_is_stack_guard(const struct thread *t, uint64_t address);

/* The same, for the kernel checking a user buffer before it copies:
   map the page now if it is promised but not there yet. */
bool vm_populate(uint64_t address, bool write);

/* The memory system calls, as POSIX describes them (PROT_ and MAP_ flags
   from inos/abi.h). Each returns its result or -errno. */
int64_t vm_mmap(uint64_t address, uint64_t length, int prot, int flags, int fd, uint64_t offset);
int64_t vm_munmap(uint64_t address, uint64_t length);
int64_t vm_mprotect(uint64_t address, uint64_t length, int prot);

/* brk: move the end of the heap (0: just say where it is). Returns the new
   end, or the old one if it cannot move (as Linux). Growing only moves the
   end; the pages come when touched. */
int64_t vm_brk(uint64_t end);

/* mlock, munlock, msync and madvise: one call over a page range. */
enum { VM_MLOCK, VM_MUNLOCK, VM_MSYNC, VM_WILLNEED, VM_DONTNEED, VM_HUGEPAGE, VM_NOHUGEPAGE, VM_PAGEOUT, VM_ADVICE };

/* Swap: write up to `want` pages of programs to swap to make room (other
   programs first). Returns how many went. May sleep. */
uint64_t vm_reclaim(uint64_t want);
uint64_t vm_reclaim_runs(void);

/* 2 MiB pages for anonymous memory (like Linux's transparent huge pages):
   never; only where the program asked (MAP_HUGETLB, MADV_HUGEPAGE: the
   default); or always. A 2 MiB page is used for a fault only if the whole
   aligned 2 MiB is in one region and nothing there is mapped yet. */
enum huge_mode { HUGE_NEVER, HUGE_MADVISE, HUGE_ALWAYS };
void vm_set_huge_mode(enum huge_mode mode);
enum huge_mode vm_huge_mode(void);
int64_t vm_range_call(uint64_t address, uint64_t length, int what);

/* fork (process.c): map every page of MAP_SHARED regions, so both
   processes have the same frames; then copy the region list. */
bool vm_prepare_fork(struct thread *t);
bool vm_copy_areas(const struct thread *from, struct thread *to);

/* Loading programs on demand (elf.c): a segment of the program file
   becomes a region of `list`, and its pages are read from the file when
   first touched. vm_load_image_now reads them all at once instead, when
   lazy loading is off ("loader eager", to compare), and counts them. */
struct vfs_node;
struct vm_area;
bool vm_add_image_segment(struct vm_area **list, const struct vfs_node *file, uint64_t vaddr,
                          uint64_t memsz, uint64_t offset, uint64_t filesz, uint64_t pte_flags);
bool vm_load_image_now(uint64_t space, struct vm_area *list, uint64_t *pages);
void vm_free_list(struct vm_area *list);
void vm_set_lazy_loading(bool on);
bool vm_lazy_loading(void);

/* Write back every page that shared file mappings wrote. Before an
   address space goes (exit, exec): it may sleep. */
void vm_sync_all(struct thread *t);

/* Pick where a new program's heap and mmap regions start (randomly, with
   ASLR on). */
void vm_new_layout(struct thread *t);

/* Forget every region (exec, or a program that has ended). */
void vm_forget(struct thread *t);

/* For SYS_VMSTAT (struct vm_stats is in inos/abi.h). */
struct vm_stats;
void vm_stats(struct vm_stats *out);
