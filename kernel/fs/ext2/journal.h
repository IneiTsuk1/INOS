#pragma once
#include <stdbool.h>
#include <stdint.h>

/* A metadata journal in the format of ext3 (JBD), so that Linux and e2fsck
   can recover a disk we crashed on, and we one of theirs (item 87).

   A file system collects the metadata blocks it changes in one transaction,
   in memory: journal_write. journal_commit puts them all in the log, then a
   commit block, and only then lets them go to their homes. After a crash,
   journal_replay copies what the last complete transactions hold to their
   homes again. So a change of several blocks happens as a whole, or not at
   all.

   Only the running transaction's blocks are here: whoever reads metadata
   asks journal_read first, and the disk if it says no.

   The caller sees to it that nothing uses the journal during a commit
   except journal_read, and that journal_write and journal_forget are called
   by one thread at a time. */
struct blockdev;
struct journal;

/* The journal of a file system of `fs_blocks` blocks, which lies in the
   `length` blocks that `map` lists (kmalloc memory: the journal's from now
   on, also if this fails). NULL, and why in *problem, if there is no memory
   or we cannot use it. */
struct journal *journal_open(struct blockdev *disk, uint32_t block_size, uint32_t fs_blocks,
                             uint32_t *map, uint32_t length, const char **problem);
void journal_close(struct journal *j);

/* After a crash: put the complete transactions where they belong. False if
   the disk failed. *blocks: how many were written. */
bool journal_replay(struct journal *j, uint32_t *blocks);

/* The most blocks one transaction can hold. */
uint32_t journal_capacity(const struct journal *j);

/* Before a change that writes up to `blocks` different blocks: get room for
   them. JOURNAL_FULL: commit first. */
enum journal_room { JOURNAL_OK, JOURNAL_FULL, JOURNAL_NO_MEMORY };
enum journal_room journal_reserve(struct journal *j, uint32_t blocks);
void journal_unreserve(struct journal *j, uint32_t blocks);

/* Copy `bytes` bytes at `offset` of a block, if the running transaction
   changed that block; else false. May be called at any time. */
bool journal_read(struct journal *j, uint32_t block, uint32_t offset, uint32_t bytes, void *out);

/* Add a changed block to the running transaction. */
bool journal_write(struct journal *j, uint32_t block, const void *data);

/* The block was given back: do not write it. */
void journal_forget(struct journal *j, uint32_t block);

/* How many blocks the running transaction has. */
uint32_t journal_used(const struct journal *j);

/* Make the running transaction, and all file data written before, durable.
   False if the disk failed: then the blocks stay in memory, and the
   journal takes no more. */
bool journal_commit(struct journal *j);

/* Get everything home, and mark the journal empty. */
bool journal_finish(struct journal *j);

/* How many blocks of memory all journals have. They keep them for the next
   transaction, up to a limit. */
uint64_t journal_buffers(void);

/* The number of transactions committed since the mount. */
uint64_t journal_commits(const struct journal *j);
