/* System calls that manage the machine's disks and network as a whole:
   statvfs, mount, umount, ping, net_renew and net_configure, and its kernel
   modules: module_load and module_unload. The kernel shell's mount,
   umount, ping and dhcp commands do the same. */
#include "syscall_internal.h"
#include "dhcp.h"
#include "dns.h"
#include "e1000e.h"
#include "ip.h"
#include "ipv6.h"
#include "module.h"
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

static int64_t ping_to(struct net_addr to, uint64_t ms, uint64_t ttl_address) {
    uint8_t ttl = 0;
    if (perm_denied(DENY_NETWORK)) return -EPERM;
    if (ms == 0 || ms > PING_MAX_MS) return -EINVAL;
    if (addr_is_zero(net_source(to))) return e1000e_present() ? -ENOTCONN : -ENODEV;
    int64_t us = icmp_ping(to, ms, &ttl);
    if (us < 0) return -ETIMEDOUT;
    uint32_t out = ttl;
    return ttl_address == 0 || copy_to_user(ttl_address, &out, sizeof(out)) ? us : -EFAULT;
}

/* ping(address, ms, &ttl): the round trip in microseconds. */
int64_t sys_ping(struct interrupt_frame *f) {
    if (ARG1 == 0 || ARG1 > 0xFFFFFFFF) return -EINVAL;
    return ping_to(addr_v4((ip_addr)ARG1), ARG2, ARG3);
}

/* The same with a struct net_address, so also for IPv6. */
int64_t sys_ping_address(struct interrupt_frame *f) {
    struct net_addr to;
    uint16_t port;
    int64_t error = net_address_from_user(ARG1, &to, &port);
    return error ? error : ping_to(to, ARG2, ARG3);
}

/* Ask DHCP again. Without an answer, the address we had stays. */
int64_t sys_net_renew(struct interrupt_frame *f) {
    (void)f;
    if (!may_manage()) return -EPERM;
    if (!e1000e_present()) return -ENODEV;
    if (!dhcp_configure()) return -ETIMEDOUT;
    ipv6_solicit();
    dns_save_config();
    return 0;
}

/* net_configure(setup): use this IPv4 address from now on, or DHCP. */
int64_t sys_net_configure(struct interrupt_frame *f) {
    struct net_setup setup;
    if (!may_manage()) return -EPERM;
    if (!copy_from_user(&setup, ARG1, sizeof(setup))) return -EFAULT;
    if (!e1000e_present()) return -ENODEV;
    if (setup.use_dhcp) return sys_net_renew(f);
    struct net_config next = {
        .address = setup.address, .netmask = setup.netmask, .gateway = setup.gateway, .dns = setup.dns,
        .fixed = true,
    };
    if (!net_config_ok(&next)) return -EINVAL;
    dhcp_use_fixed(&next);
    dns_save_config();
    return 0;
}

/* module_load(path): the module's signature decides, not only who asks. */
int64_t sys_module_load(struct interrupt_frame *f) {
    char path[PATH_MAX];
    if (!may_manage()) return -EPERM;
    int64_t error = user_path(ARG1, path);
    return error ? error : module_load(path);
}

int64_t sys_module_unload(struct interrupt_frame *f) {
    char name[MODULE_NAME_MAX];
    if (!may_manage()) return -EPERM;
    int64_t error = copy_string_from_user(name, ARG1, sizeof(name));
    return error ? error : module_unload(name);
}
