#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* The virtual file system (VFS): one set of functions for files, whatever
   file system they are stored in. Each file system driver fills in a
   struct vfs_ops, and is "mounted" at a path such as "/" or "/fat". */

#define VFS_NAME_MAX 64

/* The type is the top 4 bits of a mode, as in ext2 (and Unix). */
#define VFS_MODE_TYPE      0xF000
#define VFS_MODE_DIRECTORY 0x4000
#define VFS_MODE_FILE      0x8000
#define VFS_MODE_LINK      0xA000   /* a symbolic link */

/* How many symbolic links one path may pass through. More than this is
   almost certainly a loop, such as a link that points at itself. */
#define VFS_MAX_LINK_HOPS 8

struct vfs_ops;
struct vfs_mount;
struct blockdev;

/* How full a file system is. */
struct vfs_usage {
    const char *type;               /* the driver's */
    uint32_t block_size;            /* what its files' space is counted in */
    uint64_t blocks, free;
    bool read_only;
};

/* One file or directory. */
struct vfs_node {
    char name[VFS_NAME_MAX];
    bool is_directory;
    uint64_t size;                  /* in bytes; 0 for directories         */
    uint16_t mode;                  /* type and permissions, as in ext2    */
    uint16_t links;                 /* how many names it has               */
    uint32_t uid, gid;              /* its owner and group (perm.h)        */
    uint32_t mtime;                 /* last changed, in Unix time          */
    uint64_t id;                    /* the driver's own number for it      */
    const struct vfs_ops *ops;      /* the driver that knows how to use it */
    void *fs;                       /* which mounted instance of the driver: the
                                       driver sets it, from its own state  */
    struct vfs_mount *mount;        /* where it is mounted: the VFS sets it */
    uint32_t mount_generation;      /* which mounting of that slot it is from */
    /* The driver may keep a note here about where the last read of this
       node ended (FAT: the cluster it reached), to start the next one
       there. It is only a hint: the driver checks it, and 0 means none.
       One aligned 64-bit word, so it is read and written whole. */
    uint64_t hint;
};

/* Called once for each entry when listing a directory.
   Return false to stop early. */
typedef bool (*vfs_visit)(const struct vfs_node *entry, void *context);

/* An offset for write: the file's end, also if someone else made it longer since
   `file` was looked up. */
#define VFS_APPEND UINT64_MAX

/* A page of a file that is the block cache's own (vfs_map_page). */
struct vfs_page {
    struct blockdev *disk;
    uint64_t lba;                   /* where it is on that disk */
    uint64_t frame;
};

/* What every file system driver provides. */
struct vfs_ops {
    const char *type;                                   /* such as "fat32" */
    /* The root directory of the file system instance `fs`. */
    void (*root)(void *fs, struct vfs_node *out);
    /* Find `name` (`length` characters, not '\0'-terminated) in a directory. */
    bool (*lookup)(const struct vfs_node *dir, const char *name, size_t length,
                   struct vfs_node *out);
    /* Call `visit` for each entry in a directory. */
    void (*list)(const struct vfs_node *dir, vfs_visit visit, void *context);
    /* Copy up to `length` bytes, starting `offset` bytes into the file.
       Returns how many bytes were copied (0 at the end), or -1 on error. */
    int64_t (*read)(const struct vfs_node *file, uint64_t offset,
                    void *buffer, uint64_t length);

    /* The rest change the disk. A read-only driver leaves them NULL. */

    /* Make a new, empty file or directory called `name` in `dir`. */
    bool (*create)(const struct vfs_node *dir, const char *name, size_t length,
                   bool directory, struct vfs_node *out);
    /* Copy `length` bytes into the file at `offset`, growing it if needed; at
       VFS_APPEND: after its last byte, as it is now. Updates file->size. Returns bytes written, or -1 on error. */
    int64_t (*write)(struct vfs_node *file, uint64_t offset,
                     const void *buffer, uint64_t length);
    /* Make the file empty, giving its blocks back. */
    bool (*truncate)(struct vfs_node *file);
    /* Delete `name` from `dir`. Directories must be empty. */
    bool (*remove)(const struct vfs_node *dir, const char *name, size_t length);
    /* Move `name` in `from` to `new_name` in `to` (both on this file system).
       The new name must not exist yet. */
    bool (*rename)(const struct vfs_node *from, const char *name, size_t length,
                   const struct vfs_node *to, const char *new_name, size_t new_length);
    /* Make `name` in `dir` a symbolic link holding the text `target`. */
    bool (*symlink)(const struct vfs_node *dir, const char *name, size_t length,
                    const char *target, struct vfs_node *out);
    /* Make `name` in `dir` one more name (a hard link) for the file `file`. */
    bool (*link)(const struct vfs_node *dir, const char *name, size_t length,
                 const struct vfs_node *file);
    /* Give the node new permission bits (the low 12 of `mode`; its type
       stays), owner and group, and update `node` to match. Optional: a
       file system without owners (FAT) leaves it NULL. */
    bool (*setattr)(struct vfs_node *node, uint16_t mode, uint32_t uid, uint32_t gid);

    /* Both optional. sync: put everything changed on the disk and mark the
       file system clean (its state on the disk says so). unmount: the
       same, then free the instance. */
    bool (*sync)(void *fs);
    void (*unmount)(void *fs);

    /* Optional: make what changed so far safe from a crash, but no more
       than that: a journal can do this without tidying up. Without it, sync. */
    bool (*commit)(void *fs);

    /* Optional: how full it is. Called as read is, so it may read the disk. */
    bool (*usage)(void *fs, struct vfs_usage *out);

    /* lookup, list and read may run at the same time on one mount, as
       long as nothing changes it. Without this, every call takes the
       mount's lock alone. */
    bool shared_reads;

    /* Both optional (item 83), for a file system on a disk: see vfs_map_page
       and vfs_page_written. False if the page does not lie on the disk as
       one block of the cache, or is not (all) there. */
    bool (*map_page)(const struct vfs_node *file, uint64_t offset, bool shared, struct vfs_page *out);
    bool (*page_written)(const struct vfs_node *file, uint64_t offset, const struct vfs_page *page);

    /* sync and commit see to it themselves that no change is under way. */
    bool shared_sync;

    /* Optional (item 85): a number for each file, that stays the same as long
       as it has this name. With it, `write` may run at the same time for
       files with different numbers, also while `read`, `lookup` and `list`
       do: only calls for one file wait for each other. Needs shared_reads. */
    uint64_t (*file_key)(const struct vfs_node *file);

    /* A file's content is made when it is read, as in /proc: its size is what
       it was when it was looked up, and it may be longer or shorter by now. */
    bool live;
};

/* A number for the file system this node is on, as stat's st_dev tells it: which
   mount it is, from 1 up. It says nothing about where the kernel keeps it. */
uint64_t vfs_device(const struct vfs_node *node);

/* Is this node a symbolic link? Reading one gives the path it holds. */
static inline bool vfs_is_link(const struct vfs_node *node) {
    return (node->mode & VFS_MODE_TYPE) == VFS_MODE_LINK;
}

/* Make the file system instance `fs` of driver `ops` appear at `path`.
   `source` names where it comes from ("ata0", "tmpfs"), for the mount
   list. The path need not exist below: a mount point shows up in its
   parent's listing anyway. 0, or -EBUSY if something is mounted there
   already, -ENOSPC if the table is full, -EINVAL for a bad path.
   VFS_NO_SET_IDS: programs on it do not become their file's owner.
   VFS_READ_ONLY: nothing on it can be changed, whatever the driver could do. */
#define VFS_NO_SET_IDS 1
#define VFS_READ_ONLY  2
int vfs_mount(const char *path, const struct vfs_ops *ops, void *fs, const char *source, int flags);

/* Take the file system at `path` away (it is synced first). -EBUSY while
   files on it are open, or another mount sits inside it; -EINVAL if
   nothing is mounted there. "/" cannot be unmounted. */
int vfs_unmount(const char *path);

/* The disk `source` was pulled out: take what is mounted from it away, used or
   not. Open files and mappings of it stay, but every later call for one fails.
   -EINVAL if it is not mounted, -EBUSY if it is "/", which stays. */
int vfs_unmount_lost(const char *source);

/* Was the file system this node is on mounted with VFS_READ_ONLY? */
bool vfs_read_only(const struct vfs_node *node);

/* May a program in this file run as the file's owner or group? */
bool vfs_may_set_ids(const struct vfs_node *file);

/* Sync every mounted file system (shutdown, the sync command). */
void vfs_sync(void);

/* Only make what changed so far safe (the flusher thread). */
void vfs_commit(void);

/* Print the mount table. */
void vfs_list_mounts(void);

/* How full the file system that holds `path` is. One that does not count
   (/proc) has 0 blocks. False if there is no such path, or on a disk error. */
bool vfs_usage(const char *path, struct vfs_usage *out);

/* Call `fn` for each mount: its path, driver type, source and users, and whether
   it was mounted read-only. `fn`
   may not mount or unmount; it may be called while the VFS reads a file. */
void vfs_each_mount(void (*fn)(const char *path, const char *type, const char *source,
                               int users, bool read_only, void *context), void *context);

/* A node kept beyond one call (an open file, a mapped program, the swap
   file) holds its file system: it cannot be unmounted until released.
   vfs_hold may sleep; vfs_hold_again (for a copy of a node that is held
   already) and vfs_release never do, so the reaper can release. */
void vfs_hold(struct vfs_node *node);
void vfs_hold_again(const struct vfs_node *node);
void vfs_release(const struct vfs_node *node);

/* Find a file or directory by its path, such as "/docs/notes.txt".
   A path without a leading '/' is treated as if it had one. Symbolic
   links on the way are followed, the last one too. Every directory the
   path passes through must allow the caller to search it (perm.h): this
   and every call below that takes a path fails without that. */
bool vfs_find(const char *path, struct vfs_node *out);

/* The same, and in `real` (PATH_MAX bytes) the path it has without any
   symbolic link. */
bool vfs_find_real(const char *path, struct vfs_node *out, char *real);

/* Like vfs_find, but if the last name is a symbolic link, give the link
   itself rather than what it points to (what ls -l and rm want). */
bool vfs_find_link(const char *path, struct vfs_node *out);

/* List the directory at `path`. False if there is no such directory. */
bool vfs_list(const char *path, vfs_visit visit, void *context);

/* List a directory found earlier (getdents). False if its file system
   is gone. */
bool vfs_list_node(const struct vfs_node *dir, vfs_visit visit, void *context);

/* Read part of a file: see struct vfs_ops. */
int64_t vfs_read(const struct vfs_node *file, uint64_t offset, void *buffer, uint64_t length);

/* Read a whole file into memory from kmalloc, with a '\0' after the last
   byte. The caller kfrees it. NULL on error. file->size becomes the number
   of bytes read, if that is another one now (vfs_ops.live). */
uint8_t *vfs_read_file(struct vfs_node *file);

/* Make a new empty file (or directory) at `path`. Fails if it exists already,
   if its directory does not exist, or if the file system is read-only. */
bool vfs_create(const char *path, bool directory, struct vfs_node *out);

/* Write to a file: see struct vfs_ops. -1 on error or if read-only. */
int64_t vfs_write(struct vfs_node *file, uint64_t offset, const void *buffer, uint64_t length);

/* Item 83: the block cache's own page that holds the page of the file at
   `offset`, for a program to map, with one more reference to its frame for
   the caller (pmm_page_put). Not shared: to be mapped read-only and copied on
   the first write; it is all file, and stays as it is now. Shared: to be
   written by the program, seen by everyone who reads the file; when the
   mapping goes, vfs_unmap_page. False if that is not possible: then read
   the file into a page of your own. */
bool vfs_map_page(const struct vfs_node *file, uint64_t offset, bool shared, struct vfs_page *out);

/* A shared page was written: it goes to the disk as other writes do, and
   the file is as new. Nothing happens if the file no longer has it. */
void vfs_page_written(const struct vfs_node *file, uint64_t offset, const struct vfs_page *page);

/* A shared page is no longer mapped. Never sleeps. */
void vfs_unmap_page(const struct vfs_page *page);

/* Make a file empty. */
bool vfs_truncate(struct vfs_node *file);

/* Set a node's permission bits (low 12 bits of mode), owner and group:
   see struct vfs_ops. False if its file system cannot (or is read-only).
   It checks no permission: the caller does (chmod, chown). */
bool vfs_setattr(struct vfs_node *node, uint16_t mode, uint32_t uid, uint32_t gid);

/* Delete the file or empty directory at `path`. */
bool vfs_remove(const char *path);

/* Make a symbolic link at `path` that holds the text `target`. The target
   does not have to exist. */
bool vfs_symlink(const char *target, const char *path);

/* Make `path` a second name (a hard link) for the file at `existing`.
   Both must be on the same file system; directories cannot be linked. */
bool vfs_link(const char *existing, const char *path);

/* Copy the path held by the symbolic link at `path` into `buffer`, with
   a '\0' at the end. Returns its length, or -1 if it is not a link. */
int64_t vfs_readlink(const char *path, char *buffer, size_t size);

/* Move or rename `from` to `to`. Both must be full paths on the same file
   system, and `to` must not exist yet. */
bool vfs_rename(const char *from, const char *to);

/* The mount locks' statistics are shown by the locks command (lock.h). */
