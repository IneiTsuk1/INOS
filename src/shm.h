#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vfs.h"

/* Memory objects: pages that several address spaces map at once.

   Two kinds share the same code. A shared memory object (shm_open) is
   named, starts empty, is sized with ftruncate, and its pages are zero
   until written. A file object stands for one file that programs map with
   MAP_SHARED: its pages are the block cache's, so reading the file shows
   what a mapping wrote at once; msync, munmap and the program's end see to
   it that they go to the disk. (Where the cache's cannot be used, such as
   a hole in the file, a page is a copy, and written back then.)

   The object holds one reference to each of its pages (pmm_page_share
   counts); every mapping of a page holds one more. A page is freed when
   the object and every mapping have let go of it. The object itself lives
   while descriptors or mappings use it (and, for a shm object, while its
   name exists). */
struct mem_object;

/* shm_open: find `name` (a '/' and up to 31 more characters), or create
   it with `create` (and fail if it exists, with `exclusive`). A new one is
   the calling process's, with `mode`; one that is there must allow it to
   read, and with `write` to write (-EACCES). On success *out holds a new
   reference. Returns 0 or -errno. */
int64_t shm_open_object(const char *name, bool create, bool exclusive, bool truncate,
                        bool write, uint16_t mode, struct mem_object **out);

/* shm_unlink: remove the name (-EACCES if it is another user's). The object
   lives on while it is used. */
int64_t shm_unlink_name(const char *name);

/* The object for a file mapped MAP_SHARED, made if there is none yet. A
   new reference, or NULL if out of memory. */
struct mem_object *mem_object_for_file(const struct vfs_node *file);

/* An object over `count` frames someone else made (a window's pixels,
   item 62): it holds one more reference to each, and keeps its size. Not
   named, so only whoever made it can hand it out. NULL if out of memory. */
struct mem_object *mem_object_for_frames(const uint64_t *frames, uint64_t count);

void mem_object_get(struct mem_object *obj);
void mem_object_put(struct mem_object *obj);

/* Its size in bytes, and (shm only) a new size: pages past the end go. */
uint64_t mem_object_size(struct mem_object *obj);
int64_t mem_object_resize(struct mem_object *obj, uint64_t size);

/* Seals (F_SEAL_ bits, shm only): what may never happen to it again. A
   program that maps memory it was sent needs F_SEAL_SHRINK, or the sender
   could take the pages away under it. 0, -EINVAL, or -EPERM if sealed. */
int64_t mem_object_add_seals(struct mem_object *obj, uint32_t seals);
uint32_t mem_object_seals(struct mem_object *obj);
bool mem_object_is_file(const struct mem_object *obj);

/* The frame for page `index`, made (zeroed, or read from the file) if it
   is not there yet, with one more reference for the caller's mapping.
   0 if the page is past the end, or memory ran out (*oom says which). */
uint64_t mem_object_page(struct mem_object *obj, uint64_t index, bool *oom);

/* Page `index` was written through a mapping: write it back later. */
void mem_object_dirty(struct mem_object *obj, uint64_t index);

/* Write the dirty pages in [first, last] back to the file (file objects;
   nothing for shm). May sleep: not with a spinlock held. -EIO on error. */
int64_t mem_object_writeback(struct mem_object *obj, uint64_t first, uint64_t last);

/* For the shm command: every shared memory object. */
void shm_list(void);
