#include "process.h"
#include "heap.h"
#include "lock.h"
#include "path.h"
#include "string.h"
#include "syscall.h"
#include "thread.h"
#include "user.h"
#include "vfs.h"

/* Guards every child_status, and every thread's children[]. */
static struct lock process_lock;
/* Parents waiting for a child: woken whenever any program ends. */
static struct wait_queue waiting_parents;

static void status_put(struct child_status *st) {
    if (st && __atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(st);
}

uint8_t *process_load_file(const char *cwd, const char *given, uint64_t *size, char *name) {
    char path[PATH_MAX];
    struct vfs_node file;
    bool found = false;
    bool bare = true;
    for (const char *c = given; *c; c++) if (*c == '/') bare = false;
    if (bare && strlen(given) + 6 < sizeof(path)) {
        memcpy(path, "/bin/", 5);                /* a bare name: a program in /bin */
        memcpy(path + 5, given, strlen(given) + 1);
        found = vfs_find(path, &file);
    }
    if (!found) found = path_resolve(cwd, given, path) && vfs_find(path, &file);
    if (!found || file.is_directory) return NULL;
    uint8_t *data = vfs_read_file(&file);
    if (data == NULL) return NULL;
    *size = file.size;
    memcpy(name, file.name, 16);
    name[15] = '\0';
    return data;
}

struct spawn_setup {
    struct thread *parent;
    const int *fds;
    int nice;
    struct child_status *status;
};

/* Before the child first runs: its files, priority and status record. */
static bool setup_child(struct thread *child, void *arg) {
    struct spawn_setup *s = arg;
    if (!syscall_inherit_files(s->parent, child, s->fds)) return false;
    child->nice = s->nice;
    child->group = s->parent->group;            /* Ctrl+C reaches it too */
    child->status = s->status;
    child->exit_code = &s->status->code;
    return true;
}

int64_t process_spawn(const char *path, const char *args, const int fds[3], int nice) {
    struct thread *me = thread_current();
    uint64_t size;
    char name[16];
    uint8_t *elf = process_load_file(me->cwd, path, &size, name);
    if (elf == NULL) return -1;

    /* A free slot for the child, and its status record: one reference
       for us (the parent), one for the child. */
    int slot = -1;
    for (int i = 0; i < 16; i++) if (me->children[i] == NULL) { slot = i; break; }
    struct child_status *st = slot >= 0 ? kmalloc(sizeof(*st)) : NULL;
    if (st == NULL) {
        kfree(elf);
        return -1;
    }
    *st = (struct child_status){ -1, 139, false, 2 };   /* 139 until it says otherwise */

    struct spawn_setup setup = { me, fds, nice, st };
    struct program_io io = { me->prints_for, NULL, 0, me->keyboard_input, me->env, NULL,
                             setup_child, &setup };
    int id = user_run_program(name, elf, size, args, me->cwd, &io);
    kfree(elf);
    if (id < 0) {
        kfree(st);
        return -1;
    }
    lock_acquire(&process_lock);
    st->id = id;
    me->children[slot] = st;
    lock_release(&process_lock);
    return id;
}

int64_t process_wait(int64_t id, int *code) {
    struct thread *me = thread_current();
    lock_acquire(&process_lock);
    for (;;) {
        bool have_child = false;
        for (int i = 0; i < 16; i++) {
            struct child_status *st = me->children[i];
            if (st == NULL || (id != -1 && st->id != id)) continue;
            have_child = true;
            if (!st->done) continue;
            int found = st->id;
            *code = st->code;
            me->children[i] = NULL;
            lock_release(&process_lock);
            status_put(st);
            return found;
        }
        if (!have_child) break;
        /* Not yet: sleep until some program ends, then look again. */
        wait_queue_add(&waiting_parents, me);
        lock_release(&process_lock);
        bool ok = thread_block_interruptible();
        lock_acquire(&process_lock);
        wait_queue_remove(&waiting_parents, me);
        if (!ok) break;
    }
    lock_release(&process_lock);
    return -1;
}

void process_ended(struct child_status *st) {
    if (st == NULL) return;
    lock_acquire(&process_lock);
    st->done = true;
    wait_queue_wake_all(&waiting_parents);
    lock_release(&process_lock);
    status_put(st);
}

void process_forget_children(struct thread *t) {
    for (int i = 0; i < 16; i++) {
        lock_acquire(&process_lock);
        struct child_status *st = t->children[i];
        t->children[i] = NULL;
        lock_release(&process_lock);
        status_put(st);
    }
}

void process_exec(const char *path, const char *args) {
    struct thread *me = thread_current();
    uint64_t size;
    char name[16];
    uint8_t *elf = process_load_file(me->cwd, path, &size, name);
    if (elf == NULL) return;
    /* user_exec copies the program into the new address space and frees
       the file before it jumps there. It only returns on failure. */
    user_exec(me, elf, size, args, name);
    kfree(elf);
}
