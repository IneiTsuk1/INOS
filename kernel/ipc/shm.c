/* Memory objects: shared memory (shm_open) and shared file mappings. See
   shm.h. Every object is on one list, under objects_lock (a spinlock: it
   guards the list and the reference counts, and is held briefly). Each
   object's pages are guarded by its own mutex, since making a page may
   read the file, and writing back writes it: both sleep. A file's pages are
   the block cache's own wherever they can be (item 83). */
#include "shm.h"
#include "heap.h"
#include "lock.h"
#include "memory.h"
#include "mutex.h"
#include "perm.h"
#include "pmm.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "inos/abi.h"
#include "inos/errno.h"

#define SHM_NAME_MAX 32
#define SHM_MAX_SIZE (256ull << 20)                 /* 256 MiB per object */

struct mem_object {
    struct mem_object *next;        /* on the list of all objects          */
    int refs;                       /* descriptors, mappings, and the name */
    bool named;                     /* a shm object whose name still exists */
    char name[SHM_NAME_MAX];
    uint32_t uid, gid;              /* a shm object: whose it is, and its mode, */
    uint16_t mode;                  /* for those who open it by name (perm.h) */
    int maker;                      /* the process that made it */
    bool is_file;
    bool fixed;                     /* made from given frames: never resized */
    uint32_t seals;                 /* F_SEAL_ bits: what may no longer change; under `mutex` */
    struct vfs_node file;           /* is_file: the file it shows          */
    struct mutex mutex;             /* guards what follows                 */
    uint64_t size;                  /* bytes                                */
    uint64_t capacity;              /* entries in `frames`                 */
    uint64_t *frames;               /* per page: its frame, or 0 if not made */
    uint8_t *dirty;                 /* is_file: per page, written since read */
    /* is_file: the pages that are the block cache's own (item 83), and where
       they are on the disk: 0 for a page of ours, a copy that is read from
       the file and written back to it. */
    struct blockdev *disk;
    uint64_t *lba;
};

static struct mem_object *objects;
static struct lock objects_lock;
LOCK_STATS(shm, &objects_lock, "shm objects");

static uint64_t pages_for(uint64_t bytes) {
    return (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
}

/* Make room for `pages` entries (with the object's mutex held). */
static bool grow_table(struct mem_object *obj, uint64_t pages) {
    if (pages <= obj->capacity) return true;
    uint64_t *frames = kmalloc(pages * sizeof(uint64_t));
    uint8_t *dirty = kmalloc(pages);
    uint64_t *lba = obj->is_file ? kmalloc(pages * sizeof(uint64_t)) : NULL;
    if (frames == NULL || dirty == NULL || (obj->is_file && lba == NULL)) {
        kfree(frames);
        kfree(dirty);
        kfree(lba);
        return false;
    }
    if (lba) {                                  /* a file's table is made once */
        memset(lba, 0, pages * sizeof(uint64_t));
        obj->lba = lba;
    }
    memset(frames, 0, pages * sizeof(uint64_t));
    memset(dirty, 0, pages);
    if (obj->capacity) {
        memcpy(frames, obj->frames, obj->capacity * sizeof(uint64_t));
        memcpy(dirty, obj->dirty, obj->capacity);
    }
    kfree(obj->frames);
    kfree(obj->dirty);
    obj->frames = frames;
    obj->dirty = dirty;
    obj->capacity = pages;
    return true;
}

static struct mem_object *new_object(void) {
    struct mem_object *obj = kmalloc(sizeof(*obj));
    if (obj == NULL) return NULL;
    memset(obj, 0, sizeof(*obj));
    obj->refs = 1;
    return obj;
}

/* Let go of the pages from `first` on (with the mutex held, or alone). */
static void drop_pages(struct mem_object *obj, uint64_t first) {
    for (uint64_t i = first; i < obj->capacity; i++) {
        if (obj->frames[i] && obj->lba && obj->lba[i]) {
            struct vfs_page page = { obj->disk, obj->lba[i], obj->frames[i] };
            vfs_unmap_page(&page);
            obj->lba[i] = 0;
        }
        if (obj->frames[i]) pmm_page_put(obj->frames[i]);
        obj->frames[i] = 0;
        obj->dirty[i] = 0;
    }
}

void mem_object_get(struct mem_object *obj) {
    lock_acquire(&objects_lock);
    obj->refs++;
    lock_release(&objects_lock);
}

void mem_object_put(struct mem_object *obj) {
    if (obj == NULL) return;
    lock_acquire(&objects_lock);
    bool last = --obj->refs == 0;
    if (last) {
        for (struct mem_object **link = &objects; *link; link = &(*link)->next) {
            if (*link == obj) {
                *link = obj->next;
                break;
            }
        }
    }
    lock_release(&objects_lock);
    if (!last) return;
    /* Nobody can find it now. Mappings wrote their dirty pages back when
       they went (munmap, exit), so the pages can simply go. */
    drop_pages(obj, 0);
    if (obj->is_file) vfs_release(&obj->file);
    kfree(obj->frames);
    kfree(obj->dirty);
    kfree(obj->lba);
    kfree(obj);
}

/* ---- shm_open and shm_unlink ------------------------------------------------- */

static bool valid_name(const char *name) {
    size_t length = strlen(name);
    if (name[0] != '/' || length < 2 || length >= SHM_NAME_MAX) return false;
    for (size_t i = 1; i < length; i++) if (name[i] == '/') return false;
    return true;
}

/* With objects_lock held. */
static struct mem_object *find_named(const char *name) {
    for (struct mem_object *o = objects; o; o = o->next) {
        if (o->named && strcmp(o->name, name) == 0) return o;
    }
    return NULL;
}

int64_t shm_open_object(const char *name, bool create, bool exclusive, bool truncate,
                        bool write, uint16_t mode, struct mem_object **out) {
    if (!valid_name(name)) return -EINVAL;
    struct mem_object *fresh = create ? new_object() : NULL;
    if (create && fresh == NULL) return -ENOMEM;
    if (fresh) {
        struct thread *p = process_current();
        fresh->uid = p ? p->euid : 0;
        fresh->gid = p ? p->egid : 0;
        fresh->maker = p ? p->id : 0;
        fresh->mode = mode & 0777;
    }
    lock_acquire(&objects_lock);
    struct mem_object *obj = find_named(name);
    if (obj && create && exclusive) {
        lock_release(&objects_lock);
        kfree(fresh);
        return -EEXIST;
    }
    if (obj == NULL && !create) {
        lock_release(&objects_lock);
        return -ENOENT;
    }
    if (obj && !perm_may_ids(obj->uid, obj->gid, obj->mode, PERM_READ | (write ? PERM_WRITE : 0))) {
        lock_release(&objects_lock);
        kfree(fresh);
        return -EACCES;
    }
    if (obj) {
        obj->refs++;
        lock_release(&objects_lock);
        kfree(fresh);
    } else {
        obj = fresh;
        obj->named = true;
        obj->refs = 2;                          /* the name, and the caller */
        memcpy(obj->name, name, strlen(name) + 1);
        obj->next = objects;
        objects = obj;
        lock_release(&objects_lock);
    }
    int64_t error = truncate ? mem_object_resize(obj, 0) : 0;
    if (error) {                                /* sealed: it may not shrink */
        mem_object_put(obj);
        return error;
    }
    *out = obj;
    return 0;
}

/* Who may take its name away: its owner (or CAP_FILES). But a program that gave up
   its user's files (SYS_DENY) only what it made itself. */
static bool may_unlink(const struct mem_object *obj) {
    const struct thread *p = process_current();
    if (p == NULL || p->id == obj->maker) return true;
    return perm_owns_id(obj->uid);
}

int64_t shm_unlink_name(const char *name) {
    if (!valid_name(name)) return -EINVAL;
    lock_acquire(&objects_lock);
    struct mem_object *obj = find_named(name);
    bool allowed = obj && may_unlink(obj);
    if (allowed) obj->named = false;            /* the name's reference goes below */
    lock_release(&objects_lock);
    if (obj == NULL) return -ENOENT;
    if (!allowed) return -EACCES;
    mem_object_put(obj);
    return 0;
}

/* ---- Files mapped MAP_SHARED ---------------------------------------------------- */

/* The generation: the file system may have been unmounted under the object (a
   stick was pulled out), and another one be in its memory now. */
static bool same_file(const struct mem_object *o, const struct vfs_node *file) {
    return o->is_file && o->file.ops == file->ops && o->file.fs == file->fs && o->file.id == file->id &&
           o->file.mount_generation == file->mount_generation;
}

struct mem_object *mem_object_for_file(const struct vfs_node *file) {
    lock_acquire(&objects_lock);
    for (struct mem_object *o = objects; o; o = o->next) {
        if (same_file(o, file)) {
            o->refs++;
            lock_release(&objects_lock);
            return o;
        }
    }
    lock_release(&objects_lock);
    struct mem_object *obj = new_object();
    if (obj == NULL) return NULL;
    obj->is_file = true;
    obj->file = *file;
    obj->size = file->size;
    if (!grow_table(obj, pages_for(file->size) ? pages_for(file->size) : 1)) {
        kfree(obj);
        return NULL;
    }
    lock_acquire(&objects_lock);
    /* Someone may have made one for the same file meanwhile: use theirs. */
    for (struct mem_object *o = objects; o; o = o->next) {
        if (same_file(o, file)) {
            o->refs++;
            lock_release(&objects_lock);
            kfree(obj->frames);
            kfree(obj->dirty);
            kfree(obj->lba);
            kfree(obj);
            return o;
        }
    }
    vfs_hold_again(&obj->file);         /* the caller's open file holds it now */
    obj->next = objects;
    objects = obj;
    lock_release(&objects_lock);
    return obj;
}

struct mem_object *mem_object_for_frames(const uint64_t *frames, uint64_t count) {
    struct mem_object *obj = new_object();
    if (obj == NULL) return NULL;
    if (!grow_table(obj, count)) {
        kfree(obj);
        return NULL;
    }
    for (uint64_t i = 0; i < count; i++) {
        pmm_page_share(frames[i]);              /* the object's own reference */
        obj->frames[i] = frames[i];
    }
    obj->size = count * PAGE_SIZE;
    obj->fixed = true;
    return obj;
}

/* ---- Pages ---------------------------------------------------------------------- */

uint64_t mem_object_size(struct mem_object *obj) {
    return __atomic_load_n(&obj->size, __ATOMIC_RELAXED);
}

bool mem_object_is_file(const struct mem_object *obj) {
    return obj->is_file;
}

int64_t mem_object_resize(struct mem_object *obj, uint64_t size) {
    if (obj->is_file || obj->fixed) return -EINVAL;
    if (size > SHM_MAX_SIZE) return -EFBIG;
    mutex_lock(&obj->mutex);
    int64_t result = 0;
    if (size < obj->size && (obj->seals & F_SEAL_SHRINK)) {
        result = -EPERM;
    } else if (!grow_table(obj, pages_for(size))) {
        result = -ENOMEM;
    } else {
        /* Pages past the new end go (mappings keep theirs until unmapped,
           as POSIX allows: touching past the end afterwards gives SIGBUS
           on Linux, SIGSEGV here). A partial last page is zeroed past it. */
        drop_pages(obj, pages_for(size));
        if (size % PAGE_SIZE && obj->frames[size / PAGE_SIZE]) {
            uint8_t *page = phys_to_virt(obj->frames[size / PAGE_SIZE]);
            memset(page + size % PAGE_SIZE, 0, PAGE_SIZE - size % PAGE_SIZE);
        }
        obj->size = size;
    }
    mutex_unlock(&obj->mutex);
    return result;
}

int64_t mem_object_add_seals(struct mem_object *obj, uint32_t seals) {
    if (obj->is_file || (seals & ~(uint32_t)(F_SEAL_SEAL | F_SEAL_SHRINK))) return -EINVAL;
    mutex_lock(&obj->mutex);                    /* no resize is half done */
    int64_t result = obj->seals & F_SEAL_SEAL ? -EPERM : 0;
    if (result == 0) obj->seals |= seals;
    mutex_unlock(&obj->mutex);
    return result;
}

uint32_t mem_object_seals(struct mem_object *obj) {
    return __atomic_load_n(&obj->seals, __ATOMIC_RELAXED);
}

/* A file's page: the block cache's own, so that what the mapping writes
   and what read() and write() see is one and the same. 0 if it cannot be. */
static uint64_t cached_page(struct mem_object *obj, uint64_t index) {
    struct vfs_page page;
    if (!vfs_map_page(&obj->file, index * PAGE_SIZE, true, &page)) return 0;
    obj->disk = page.disk;                      /* a file is on one disk */
    obj->lba[index] = page.lba;
    return page.frame;
}

/* A page of our own: zeroed, or with a copy of the file's. */
static uint64_t copied_page(struct mem_object *obj, uint64_t index, bool *oom) {
    uint64_t frame = pmm_alloc_page_for(obj->is_file ? PAGE_FILE : PAGE_SHARED);
    if (frame == 0) {
        *oom = true;
        return 0;
    }
    uint8_t *data = phys_to_virt(frame);
    memset(data, 0, PAGE_SIZE);
    if (obj->is_file) {
        uint64_t at = index * PAGE_SIZE;
        uint64_t n = obj->size - at < PAGE_SIZE ? obj->size - at : PAGE_SIZE;
        vfs_read(&obj->file, at, data, n);
    }
    return frame;
}

uint64_t mem_object_page(struct mem_object *obj, uint64_t index, bool *oom) {
    *oom = false;
    mutex_lock(&obj->mutex);
    uint64_t frame = 0;
    if (index < pages_for(obj->size) && index < obj->capacity) {
        frame = obj->frames[index];
        if (frame == 0) {
            frame = obj->is_file ? cached_page(obj, index) : 0;
            if (frame == 0) frame = copied_page(obj, index, oom);
            obj->frames[index] = frame;
        }
        if (frame) pmm_page_share(frame);       /* the caller's mapping */
    }
    mutex_unlock(&obj->mutex);
    return frame;
}

void mem_object_dirty(struct mem_object *obj, uint64_t index) {
    if (!obj->is_file) return;
    mutex_lock(&obj->mutex);
    if (index < obj->capacity && obj->frames[index]) obj->dirty[index] = 1;
    mutex_unlock(&obj->mutex);
}

int64_t mem_object_writeback(struct mem_object *obj, uint64_t first, uint64_t last) {
    if (!obj->is_file) return 0;
    int64_t result = 0;
    mutex_lock(&obj->mutex);
    for (uint64_t i = first; i <= last && i < obj->capacity && i < pages_for(obj->size); i++) {
        if (!obj->dirty[i] || obj->frames[i] == 0) continue;
        uint64_t at = i * PAGE_SIZE;
        if (obj->lba[i]) {                      /* it is in the cache already */
            struct vfs_page page = { obj->disk, obj->lba[i], obj->frames[i] };
            obj->dirty[i] = 0;
            vfs_page_written(&obj->file, at, &page);
            continue;
        }
        uint64_t n = obj->size - at < PAGE_SIZE ? obj->size - at : PAGE_SIZE;
        /* Only the bytes inside the file: a mapping never makes it longer. */
        if (vfs_write(&obj->file, at, phys_to_virt(obj->frames[i]), n) != (int64_t)n) result = -EIO;
        else obj->dirty[i] = 0;
    }
    mutex_unlock(&obj->mutex);
    return result;
}

void shm_list(void) {
    lock_acquire(&objects_lock);
    int n = 0;
    for (struct mem_object *o = objects; o; o = o->next) {
        uint64_t made = 0;
        for (uint64_t i = 0; i < o->capacity; i++) made += o->frames[i] != 0;
        if (o->is_file) {
            kprintf("  file  %8lu bytes  %5lu pages in memory  %d users  %s\n", o->size, made,
                    o->refs, o->file.name);
        } else {
            kprintf("  shm   %8lu bytes  %5lu pages in memory  %d users  %s%s\n", o->size, made,
                    o->refs - (o->named ? 1 : 0), o->name, o->named ? "" : " (unlinked)");
        }
        n++;
    }
    lock_release(&objects_lock);
    if (n == 0) kprintf("  (no shared memory objects)\n");
}
