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

   There is no copy-on-write: that pays off when fork makes a copy of a
   whole address space, and programs here start with spawn instead, in a
   fresh address space with nothing to share. */

/* A page fault at `address` by the running program: map the page if a
   region promises it. False if not (a real fault: the program ends). */
bool vm_fault(uint64_t address, bool write);

/* The same, for the kernel checking a user buffer before it copies:
   map the page now if it is promised but not there yet. */
bool vm_populate(uint64_t address, bool write);

/* mmap(address or 0, length, flags, file or -1) -> address, or -1.
   munmap(address, length). */
#define MMAP_WRITE     1            /* the program may write to it             */
#define MMAP_POPULATE  2            /* map every page now (to compare speeds)  */
int64_t vm_mmap(uint64_t address, uint64_t length, uint64_t flags, int64_t file);
int64_t vm_munmap(uint64_t address, uint64_t length);

/* SYS_MEMORY: make the heap `pages` long. Growing only moves its end; the
   pages come when touched. */
int64_t vm_set_heap(uint64_t pages);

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

/* Forget every region (exec, or a program that has ended). */
void vm_forget(struct thread *t);

/* For SYS_VMSTAT: page faults this program needed, and free memory. */
struct vm_stats {
    uint64_t faults;                /* heap, stack and mmap pages it got by touching them */
    uint64_t mapped_pages;          /* pages its mmap regions have now */
    uint64_t free_pages;            /* free physical pages, in all     */
    uint64_t image_pages;           /* its program's pages loaded from the file so far */
};
void vm_stats(struct vm_stats *out);
