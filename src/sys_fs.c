/* System calls for paths, directories and file systems: open, stat, access,
   getdents, mkdir, rename, links, chmod, chdir, umask, sync, statvfs, mount and
   umount. */
#include "syscall_internal.h"
#include "open_file.h"
#include "blockdev.h"
#include "caps.h"
#include "crypt.h"
#include "devfs.h"
#include "heap.h"
#include "path.h"
#include "perm.h"
#include "shm.h"
#include "storage.h"
#include "string.h"
#include "thread.h"
#include "vfs.h"

/* ---- Paths ----------------------------------------------------------------- */

int64_t user_path(uint64_t address, char *path) {
    char given[PATH_MAX];
    int64_t error = copy_string_from_user(given, address, sizeof(given));
    if (error) return error;
    if (given[0] == '\0') return -ENOENT;                  /* POSIX: "" is no file */
    return path_resolve(process_current()->cwd, given, path) ? 0 : -ENAMETOOLONG;
}

/* `path` without its last name, in `parent`. */
void parent_of(const char *path, char *parent) {
    size_t length = strlen(path), cut = 0;
    for (size_t i = 0; i < length; i++) if (path[i] == '/') cut = i;
    memcpy(parent, path, cut);
    parent[cut] = '\0';
    if (cut == 0) memcpy(parent, "/", 2);
}

int64_t path_error(const char *path) {
    /* Up from the end to the first directory that is there. In a loop: a path
       can be 63 names deep, and once this called itself for each, any program
       could run the kernel out of stack with a stat(). */
    char at[PATH_MAX], parent[PATH_MAX];
    struct vfs_node n;
    memcpy(at, path, strlen(path) + 1);
    for (;;) {
        parent_of(at, parent);
        if (vfs_find(parent, &n)) break;
        if (strcmp(parent, "/") == 0) return -ENOENT;
        memcpy(at, parent, sizeof(at));
    }
    if (!n.is_directory) return -ENOTDIR;
    return perm_may(&n, PERM_EXEC) ? -ENOENT : -EACCES;     /* may not look inside */
}

/* May the caller add an entry to, or (with `entry`) take `entry` out of,
   the directory that holds `path`? 0, or why not. Needs write and search
   permission on the directory, and in a sticky one (/tmp) to own the
   entry or the directory. */
int64_t may_change_entry(const char *path, const struct vfs_node *entry) {
    char parent[PATH_MAX];
    struct vfs_node dir;
    parent_of(path, parent);
    if (!vfs_find(parent, &dir)) return path_error(path);
    if (!dir.is_directory) return -ENOTDIR;
    if (!perm_may(&dir, PERM_WRITE | PERM_EXEC)) return -EACCES;
    if (vfs_read_only(&dir)) return -EROFS;
    if (entry && !perm_sticky_ok(&dir, entry)) return -EPERM;
    return 0;
}

/* A file the caller just made is theirs, with the mode it asked for less
   its umask. (FAT keeps no owners: there it stays as the driver made it.) */
static void give_to_caller(struct vfs_node *node, uint64_t mode) {
    struct thread *p = process_current();
    if (node->ops->setattr == NULL || p == NULL) return;
    vfs_setattr(node, (uint16_t)(mode & 07777 & ~p->umask), p->euid, p->egid);
}

/* ---- open -------------------------------------------------------------------- */

int64_t sys_open(struct interrupt_frame *f) {
    int flags = (int)ARG2;
    char path[PATH_MAX];
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    int access = flags & O_ACCMODE;
    if (access == 3) return -EINVAL;
    struct open_file *file = new_file(FILE_DISK, flags & (O_ACCMODE | O_APPEND | O_NONBLOCK));
    if (file == NULL) return -ENOMEM;
again:
    error = 0;
    bool exists = vfs_find(path, &file->node);
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) error = -EEXIST;
    else if (!exists && !(flags & O_CREAT)) error = path_error(path);
    else if (!exists && (error = may_change_entry(path, NULL)) != 0) {
        /* may not make files in that directory */
    } else if (!exists) {
        if (vfs_create(path, false, &file->node)) {
            give_to_caller(&file->node, ARG3);  /* the mode argument, less the umask */
        } else {
            error = path_error(path);
            if (error == -ENOENT && vfs_find(path, &file->node)) {
                /* Another program made it just now. */
                if (!(flags & O_EXCL)) goto again;
                error = -EEXIST;
            } else if (error == -ENOENT) {
                char parent[PATH_MAX];
                struct vfs_node dir;
                parent_of(path, parent);
                if (vfs_find(parent, &dir)) error = -EROFS;   /* the directory is there */
            }
        }
    } else if (!perm_may(&file->node, (access != O_WRONLY ? PERM_READ : 0) |
                                      (access != O_RDONLY || (flags & O_TRUNC) ? PERM_WRITE : 0))) {
        error = -EACCES;                        /* its mode does not allow it (item 71) */
    } else if (!file->node.is_directory && vfs_read_only(&file->node) &&
               (access != O_RDONLY || (flags & O_TRUNC))) {
        error = -EROFS;
    } else if (devfs_is_sound(&file->node, access != O_RDONLY) && perm_denied(DENY_SOUND)) {
        error = -EACCES;
    } else if (file->node.is_directory) {
        if (access != O_RDONLY) error = -EISDIR;
        file->kind = FILE_DIR;
    } else if (flags & O_DIRECTORY) {
        error = -ENOTDIR;
    } else if ((flags & O_TRUNC) && access != O_RDONLY && file->node.size > 0 &&
               !vfs_truncate(&file->node)) {
        error = -EROFS;
    }
    if (error) {
        kfree(file);
        return error;
    }
    vfs_hold(&file->node);                      /* no unmount while it is open */
    int64_t fd = install_file(file, flags & O_CLOEXEC);
    if (fd < 0) {
        vfs_release(&file->node);
        kfree(file);
    }
    return fd;
}

/* ---- stat, access, getdents -------------------------------------------------- */

static void fill_stat(struct stat *st, const struct vfs_node *n) {
    memset(st, 0, sizeof(*st));
    uint32_t type = vfs_is_link(n) ? S_IFLNK : n->is_directory ? S_IFDIR : S_IFREG;
    uint32_t perms = n->mode & 07777;
    if (perms == 0 && n->ops->setattr == NULL) perms = n->is_directory ? 0755 : 0644;
    st->st_mode = type | perms;
    st->st_uid = n->uid;
    st->st_gid = n->gid;
    st->st_dev = vfs_device(n);
    st->st_ino = n->id;
    st->st_nlink = n->links ? n->links : 1;
    st->st_size = (int64_t)n->size;
    st->st_blksize = 4096;
    st->st_blocks = (int64_t)((n->size + 511) / 512);
    st->st_atime = st->st_mtime = st->st_ctime = n->mtime;
}

static int64_t stat_path(uint64_t path_address, uint64_t info, bool follow) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(path_address, path);
    if (error) return error;
    if (!(follow ? vfs_find(path, &n) : vfs_find_link(path, &n))) return path_error(path);
    struct stat st;
    fill_stat(&st, &n);
    return copy_to_user(info, &st, sizeof(st)) ? 0 : -EFAULT;
}

int64_t sys_stat(struct interrupt_frame *f) {
    return stat_path(ARG1, ARG2, true);
}

int64_t sys_lstat(struct interrupt_frame *f) {
    return stat_path(ARG1, ARG2, false);
}

int64_t sys_fstat(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    if (file == NULL) return -EBADF;
    struct stat st;
    if (file->kind == FILE_DISK || file->kind == FILE_DIR) {
        fill_stat(&st, &file->node);
    } else {
        memset(&st, 0, sizeof(st));
        st.st_nlink = 1;
        st.st_blksize = 4096;
        if (file->kind == FILE_SHM) {
            st.st_mode = S_IFREG | 0600;
            st.st_size = mem_object_size(file->object);
        } else if (file->kind == FILE_PIPE_READ || file->kind == FILE_PIPE_WRITE) st.st_mode = S_IFIFO | 0600;
        else if (file->kind == FILE_SOCKET || file->kind == FILE_UNIX) st.st_mode = S_IFSOCK | 0777;
        else if (file->kind == FILE_EVENT || file->kind == FILE_DEVICES) st.st_mode = 0600;      /* no type, as on Linux */
        else st.st_mode = S_IFCHR | 0620;      /* a terminal, a stream of sound */
    }
    return copy_to_user(ARG2, &st, sizeof(st)) ? 0 : -EFAULT;
}

int64_t sys_access(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    if (ARG2 & ~(uint64_t)(R_OK | W_OK | X_OK)) return -EINVAL;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    /* By the real ids, as POSIX says: a set-user-id program asks whether
       the user who started it could. (Root may read and write anything.) */
    int mask = (ARG2 & R_OK ? PERM_READ : 0) | (ARG2 & W_OK ? PERM_WRITE : 0) |
               (ARG2 & X_OK ? PERM_EXEC : 0);
    if (!perm_may_real(&n, mask)) return -EACCES;
    return (ARG2 & W_OK) && vfs_read_only(&n) ? -EROFS : 0;
}

/* getdents: fill a buffer with directory entries, from the next one on. */
struct dirent_fill {
    uint64_t skip, seen;
    uint8_t *out;
    size_t size, used;
    bool full;
};

static bool fill_dirent(const struct vfs_node *entry, void *context) {
    struct dirent_fill *d = context;
    if (d->seen++ < d->skip) return true;
    size_t name = strlen(entry->name);
    size_t reclen = (sizeof(struct inos_dirent) + name + 1 + 7) & ~7ul;
    if (d->used + reclen > d->size) {
        d->full = true;
        d->seen--;
        return false;                           /* the rest next time */
    }
    struct inos_dirent *e = (struct inos_dirent *)(d->out + d->used);
    memset(e, 0, reclen);
    e->d_ino = entry->id;
    e->d_off = (int64_t)d->seen;
    e->d_reclen = (uint16_t)reclen;
    e->d_type = vfs_is_link(entry) ? DT_LNK : entry->is_directory ? DT_DIR : DT_REG;
    memcpy(e->d_name, entry->name, name + 1);
    d->used += reclen;
    return true;
}

int64_t sys_getdents(struct interrupt_frame *f) {
    struct open_file *file = get_file(ARG1);
    uint64_t size = ARG3;
    if (file == NULL) return -EBADF;
    if (file->kind != FILE_DIR) return -ENOTDIR;
    if (size > IO_MAX) size = IO_MAX;
    if (!user_buffer_ok(ARG2, size, true)) return -EFAULT;
    uint8_t *buffer = kmalloc(size ? size : 1);
    if (buffer == NULL) return -ENOMEM;
    struct dirent_fill d = { file->offset, 0, buffer, size, 0, false };
    vfs_list_node(&file->node, fill_dirent, &d);
    int64_t result = (int64_t)d.used;
    if (d.used == 0 && d.full) result = -EINVAL;           /* not even one fits */
    else if (d.used > 0 && !copy_to_user(ARG2, buffer, d.used)) result = -EFAULT;
    else file->offset = d.seen;
    kfree(buffer);
    return result;
}

/* ---- Names: mkdir, rmdir, unlink, rename, links, chdir --------------------- */

int64_t sys_mkdir(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (vfs_find_link(path, &n)) return -EEXIST;
    if ((error = may_change_entry(path, NULL)) != 0) return error;
    if (vfs_create(path, true, &n)) {
        give_to_caller(&n, ARG2);
        return 0;
    }
    error = path_error(path);
    return error == -ENOENT && vfs_find(path, &n) ? -EEXIST : error;
}

static bool count_entry(const struct vfs_node *entry, void *context) {
    if (strcmp(entry->name, ".") != 0 && strcmp(entry->name, "..") != 0) (*(int *)context)++;
    return true;
}

int64_t sys_rmdir(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find_link(path, &n)) return path_error(path);
    if (!n.is_directory) return -ENOTDIR;
    if (strcmp(path, "/") == 0) return -EBUSY;
    if ((error = may_change_entry(path, &n)) != 0) return error;
    int entries = 0;
    vfs_list_node(&n, count_entry, &entries);
    if (entries > 0) return -ENOTEMPTY;
    return vfs_remove(path) ? 0 : -EBUSY;      /* a mount point, or read-only */
}

int64_t sys_unlink(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find_link(path, &n)) return path_error(path);
    if (n.is_directory) return -EISDIR;         /* rmdir is for directories */
    if ((error = may_change_entry(path, &n)) != 0) return error;
    return vfs_remove(path) ? 0 : -EROFS;
}

int64_t sys_rename(struct interrupt_frame *f) {
    char from[PATH_MAX], to[PATH_MAX];
    struct vfs_node a, b;
    int64_t error = user_path(ARG1, from);
    if (!error) error = user_path(ARG2, to);
    if (error) return error;
    if (!vfs_find_link(from, &a)) return path_error(from);
    if (strcmp(from, to) == 0) return 0;
    if ((error = may_change_entry(from, &a)) != 0) return error;
    bool replacing = vfs_find_link(to, &b);
    if ((error = may_change_entry(to, replacing ? &b : NULL)) != 0) return error;
    /* POSIX: an existing `to` is replaced, if it is the same kind of thing. */
    if (replacing) {
        if (b.is_directory && !a.is_directory) return -EISDIR;
        if (!b.is_directory && a.is_directory) return -ENOTDIR;
        if (b.is_directory) {
            int entries = 0;
            vfs_list_node(&b, count_entry, &entries);
            if (entries > 0) return -ENOTEMPTY;
        }
        if (!vfs_remove(to)) return -EBUSY;
    }
    if (vfs_rename(from, to)) return 0;
    char parent[PATH_MAX];
    parent_of(to, parent);
    return vfs_find(parent, &b) ? -EXDEV : path_error(to);   /* there: another file system */
}

int64_t sys_link(struct interrupt_frame *f) {
    char from[PATH_MAX], to[PATH_MAX];
    struct vfs_node a, b;
    int64_t error = user_path(ARG1, from);
    if (!error) error = user_path(ARG2, to);
    if (error) return error;
    if (!vfs_find(from, &a)) return path_error(from);
    if (a.is_directory) return -EPERM;
    if (vfs_find_link(to, &b)) return -EEXIST;
    if ((error = may_change_entry(to, NULL)) != 0) return error;
    return vfs_link(from, to) ? 0 : -EXDEV;    /* another file system (or FAT: no links) */
}

int64_t sys_symlink(struct interrupt_frame *f) {
    char target[PATH_MAX], path[PATH_MAX];
    struct vfs_node n;
    int64_t error = copy_string_from_user(target, ARG1, sizeof(target));
    if (!error) error = user_path(ARG2, path);
    if (error) return error;
    if (vfs_find_link(path, &n)) return -EEXIST;
    if ((error = may_change_entry(path, NULL)) != 0) return error;
    if (vfs_symlink(target, path)) {
        if (vfs_find_link(path, &n)) give_to_caller(&n, 0777);
        return 0;
    }
    error = path_error(path);
    return error == -ENOENT ? -EPERM : error;   /* the file system has no links (FAT) */
}

int64_t sys_readlink(struct interrupt_frame *f) {
    char path[PATH_MAX], target[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find_link(path, &n)) return path_error(path);
    if (!vfs_is_link(&n)) return -EINVAL;
    int64_t length = vfs_readlink(path, target, sizeof(target));
    if (length < 0) return -EIO;
    if ((uint64_t)length > ARG3) length = (int64_t)ARG3;    /* cut short, without a '\0' */
    return copy_to_user(ARG2, target, (uint64_t)length) ? length : -EFAULT;
}

int64_t sys_chdir(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    if (!n.is_directory) return -ENOTDIR;
    if (!perm_may(&n, PERM_EXEC)) return -EACCES;
    memcpy(process_current()->cwd, path, strlen(path) + 1);
    return 0;
}

/* ---- chmod, chown (item 71) ----------------------------------------------- */

/* Only the owner (or CAP_FILES) may change a file's mode. A user without
   that may not give a file a group they are not in with the set-group-id
   bit (POSIX: it is silently dropped). */
static int64_t change_mode(struct vfs_node *n, uint64_t mode) {
    if (!perm_owns(n)) return -EPERM;
    if (vfs_read_only(n)) return -EROFS;
    struct thread *p = process_current();
    if (p && !caps_have(CAP_FILES) && n->gid != p->egid) mode &= ~(uint64_t)PERM_SETGID;
    return vfs_setattr(n, (uint16_t)(mode & 07777), n->uid, n->gid) ? 0 :
           n->ops->setattr ? -EROFS : -EPERM;
}

/* Only CAP_FILES may give a file away; its owner may change its group to their
   own group. A change of owner or group drops set-user-id and set-group-id,
   so a file cannot become someone else's program that runs as them. */
static int64_t change_owner(struct vfs_node *n, uint64_t uid_arg, uint64_t gid_arg) {
    struct thread *p = process_current();
    uint32_t uid = uid_arg == (uint64_t)-1 || (uint32_t)uid_arg == UINT32_MAX ? n->uid : (uint32_t)uid_arg;
    uint32_t gid = gid_arg == (uint64_t)-1 || (uint32_t)gid_arg == UINT32_MAX ? n->gid : (uint32_t)gid_arg;
    if (!perm_owns(n)) return -EPERM;
    if (vfs_read_only(n)) return -EROFS;
    if (p && !caps_have(CAP_FILES) && (uid != n->uid || (gid != n->gid && gid != p->egid))) return -EPERM;
    uint16_t mode = n->mode & 07777;
    if (uid != n->uid || gid != n->gid) mode &= (uint16_t)~(PERM_SETUID | PERM_SETGID);
    return vfs_setattr(n, mode, uid, gid) ? 0 : n->ops->setattr ? -EROFS : -EPERM;
}

int64_t sys_chmod(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    return change_mode(&n, ARG2);
}

int64_t sys_chown(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node n;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &n)) return path_error(path);
    return change_owner(&n, ARG2, ARG3);
}

/* The node behind descriptor fd, for fchmod and fchown. */
static struct vfs_node *file_node(uint64_t fd) {
    struct open_file *file = get_file(fd);
    if (file == NULL || (file->kind != FILE_DISK && file->kind != FILE_DIR)) return NULL;
    return &file->node;
}

int64_t sys_fchmod(struct interrupt_frame *f) {
    struct vfs_node *n = file_node(ARG1);
    return n ? change_mode(n, ARG2) : -EBADF;
}

int64_t sys_fchown(struct interrupt_frame *f) {
    struct vfs_node *n = file_node(ARG1);
    return n ? change_owner(n, ARG2, ARG3) : -EBADF;
}

int64_t sys_getcwd(struct interrupt_frame *f) {
    const char *cwd = process_current()->cwd;
    uint64_t length = strlen(cwd) + 1;
    if (length > ARG2) return -ERANGE;
    return copy_to_user(ARG1, cwd, length) ? (int64_t)length : -EFAULT;
}

int64_t sys_umask(struct interrupt_frame *f) {
    struct thread *t = process_current();
    uint32_t old = t->umask;
    t->umask = ARG1 & 0777;
    return old;
}

int64_t sys_sync(struct interrupt_frame *f) {
    (void)f;
    storage_sync();                 /* the block cache writes back: until now some of it waited */
    return 0;
}

/* ---- Whole file systems ------------------------------------------------------ */

#define DISK_CRYPT_FIRST_SIZE 144   /* struct disk_crypt's first version */
#define WORD_MAX 16                 /* the name of a disk or a file system type */

int64_t sys_statvfs(struct interrupt_frame *f) {
    char path[PATH_MAX];
    struct vfs_node node;
    struct vfs_usage usage;
    int64_t error = user_path(ARG1, path);
    if (error) return error;
    if (!vfs_find(path, &node)) return -ENOENT;
    if (!vfs_usage(path, &usage)) return -EIO;
    struct statvfs st = {
        .f_bsize = usage.block_size, .f_frsize = usage.block_size,
        .f_blocks = usage.blocks, .f_bfree = usage.free, .f_bavail = usage.free,
        .f_flag = usage.read_only ? ST_RDONLY : 0, .f_namemax = VFS_NAME_MAX - 1,
    };
    return copy_to_user(ARG2, &st, sizeof(st)) ? 0 : -EFAULT;
}

/* mount(source, path, type): a disk's name ("vda1"), where, and "ext2",
   "fat32", or 0 for whatever is on it. */
static int64_t mount_with(struct interrupt_frame *f, int flags) {
    char source[WORD_MAX], path[PATH_MAX], type[WORD_MAX] = "";
    if (!caps_have(CAP_MOUNT)) return -EPERM;
    int64_t error = copy_string_from_user(source, ARG1, sizeof(source));
    if (!error) error = user_path(ARG2, path);
    if (!error && ARG3) error = copy_string_from_user(type, ARG3, sizeof(type));
    if (error) return error;
    return storage_mount(source, path, type[0] ? type : NULL, flags);
}

int64_t sys_mount(struct interrupt_frame *f) {
    return mount_with(f, 0);
}

/* mount_flags(source, path, type, flags): the same, saying whether it may be
   changed (MOUNT_WRITE) or not (MOUNT_READ_ONLY). */
int64_t sys_mount_flags(struct interrupt_frame *f) {
    if (ARG4 != MOUNT_WRITE && ARG4 != MOUNT_READ_ONLY && ARG4 != 0) return -EINVAL;
    return mount_with(f, (int)ARG4);
}

/* disk_read and disk_write(name, sector, count, buffer): how many sectors. */
static int64_t raw(struct interrupt_frame *f, bool write) {
    char name[WORD_MAX];
    if (!caps_have(CAP_MOUNT)) return -EPERM;
    if (ARG3 > DISK_SECTORS_MAX) return -EINVAL;
    int64_t error = copy_string_from_user(name, ARG1, sizeof(name));
    if (error) return error;
    uint32_t count = (uint32_t)ARG3, bytes = count * SECTOR_SIZE;
    uint8_t *data = kmalloc(bytes ? bytes : 1);
    if (data == NULL) return -ENOMEM;
    if (write) {
        error = copy_from_user(data, ARG4, bytes) ? 0 : -EFAULT;
        if (!error) error = storage_raw_write(name, ARG2, count, data);
    } else {
        error = storage_raw_read(name, ARG2, count, data);
        if (!error && !copy_to_user(ARG4, data, bytes)) error = -EFAULT;
    }
    kfree(data);
    return error ? error : count;
}

int64_t sys_disk_read(struct interrupt_frame *f) { return raw(f, false); }
int64_t sys_disk_write(struct interrupt_frame *f) { return raw(f, true); }

/* disk_crypt(request): struct disk_crypt says what. */
int64_t sys_disk_crypt(struct interrupt_frame *f) {
    struct disk_crypt a;
    struct crypt_setup s;
    if (!caps_have(CAP_MOUNT)) return -EPERM;
    int64_t error = copy_struct_from_user(&a, sizeof(a), DISK_CRYPT_FIRST_SIZE, ARG1);
    if (error) return error;
    a.disk[sizeof(a.disk) - 1] = a.name[sizeof(a.name) - 1] = '\0';
    if (a.action == DISK_CRYPT_CLOSE) return storage_crypt_close(a.name);
    if (a.action != DISK_CRYPT_OPEN || (a.flags & ~(uint32_t)DISK_CRYPT_READ_ONLY) || a.reserved || a.key_bytes > sizeof(s.key)) {
        error = -EINVAL;
    } else {
        s = (struct crypt_setup){ .start = a.start, .sectors = a.sectors, .first = a.first, .sector_size = a.sector_size,
                                  .read_only = a.flags & DISK_CRYPT_READ_ONLY, .key_bytes = a.key_bytes };
        memcpy(s.key, a.key, sizeof(s.key));
        memset(a.name, 0, sizeof(a.name));
        error = storage_crypt_open(a.disk, &s, a.name);
        memset(&s, 0, sizeof(s));
        __asm__ volatile("" : : "r"(&s) : "memory");        /* the key does not stay on the stack */
    }
    memset(a.key, 0, sizeof(a.key));
    __asm__ volatile("" : : "r"(&a) : "memory");
    if (error) return error;
    return copy_to_user(ARG1 + offsetof(struct disk_crypt, name), a.name, sizeof(a.name)) ? 0 : -EFAULT;
}

int64_t sys_umount(struct interrupt_frame *f) {
    char path[PATH_MAX];
    if (!caps_have(CAP_MOUNT)) return -EPERM;
    int64_t error = user_path(ARG1, path);
    return error ? error : storage_unmount(path);
}
