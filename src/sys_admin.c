/* System calls that manage the machine's disks and network as a whole:
   statvfs, mount, umount, ping and net_renew. The kernel shell's mount,
   umount, ping and dhcp commands do the same. */
#include "syscall_internal.h"
#include "dhcp.h"
#include "dns.h"
#include "e1000e.h"
#include "ip.h"
#include "net.h"
#include "path.h"
#include "perm.h"
#include "storage.h"
#include "string.h"
#include "syscall.h"
#include "vfs.h"
#include "inos/errno.h"

#define WORD_MAX 16                 /* the name of a disk or a file system type */

/* Root, and with every right it began with: an app that root runs has only
   those its manifest asks for. */
static bool may_manage(void) {
    return perm_root() && !perm_denied(DENY_ALL);
}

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
int64_t sys_mount(struct interrupt_frame *f) {
    char source[WORD_MAX], path[PATH_MAX], type[WORD_MAX] = "";
    if (!may_manage()) return -EPERM;
    int64_t error = copy_string_from_user(source, ARG1, sizeof(source));
    if (!error) error = user_path(ARG2, path);
    if (!error && ARG3) error = copy_string_from_user(type, ARG3, sizeof(type));
    if (error) return error;
    return storage_mount(source, path, type[0] ? type : NULL);
}

int64_t sys_umount(struct interrupt_frame *f) {
    char path[PATH_MAX];
    if (!may_manage()) return -EPERM;
    int64_t error = user_path(ARG1, path);
    return error ? error : vfs_unmount(path);
}

/* ping(address, ms, &ttl): the round trip in microseconds. */
int64_t sys_ping(struct interrupt_frame *f) {
    uint8_t ttl = 0;
    if (perm_denied(DENY_NETWORK)) return -EPERM;
    if (ARG1 == 0 || ARG1 > 0xFFFFFFFF || ARG2 == 0 || ARG2 > PING_MAX_MS) return -EINVAL;
    if (!e1000e_present()) return -ENODEV;
    if (net.address == 0) return -ENOTCONN;
    int64_t us = icmp_ping((ip_addr)ARG1, ARG2, &ttl);
    if (us < 0) return -ETIMEDOUT;
    uint32_t out = ttl;
    return ARG3 == 0 || copy_to_user(ARG3, &out, sizeof(out)) ? us : -EFAULT;
}

/* Ask DHCP again. Without an answer, the address we had stays. */
int64_t sys_net_renew(struct interrupt_frame *f) {
    (void)f;
    if (!may_manage()) return -EPERM;
    if (!e1000e_present()) return -ENODEV;
    if (!dhcp_configure()) return -ETIMEDOUT;
    dns_save_config();
    return 0;
}
