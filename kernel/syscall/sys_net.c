/* System calls for the network: sockets for TCP and UDP, ping, and how the
   machine is connected. */
#include "syscall_internal.h"
#include "open_file.h"
#include "caps.h"
#include "dhcp.h"
#include "dns.h"
#include "netdev.h"
#include "heap.h"
#include "ip.h"
#include "ipv6.h"
#include "memory.h"
#include "net.h"
#include "perm.h"
#include "socket.h"
#include "string.h"
#include "thread.h"

/* ---- Sockets (step 51) ---------------------------------------------------------- */

/* Put `s` in the program's file table. Returns its number, or -errno (and
   closes it) if the table is full. */
static int64_t socket_fd(struct socket *s) {
    struct open_file *f = new_file(FILE_SOCKET, O_RDWR);
    if (f == NULL) {
        socket_close(s);
        return -ENOMEM;
    }
    f->socket = s;
    int64_t fd = install_file(f, false);
    if (fd < 0) {
        kfree(f);
        socket_close(s);
    }
    return fd;
}

/* The open file with number `fd`, or NULL if that is not a socket. */
static struct open_file *get_socket(uint64_t fd, int64_t *error) {
    struct open_file *f = get_file(fd);
    *error = f == NULL ? -EBADF : f->kind != FILE_SOCKET ? -ENOTSOCK : 0;
    return *error ? NULL : f;
}

static bool nonblocking(const struct open_file *f) {
    return __atomic_load_n(&f->flags, __ATOMIC_RELAXED) & O_NONBLOCK;
}

/* A program's struct net_address, and the kernel's form of it. */
static int64_t net_address_from_user(uint64_t address, struct net_addr *out, uint16_t *port) {
    struct net_address a;
    if (!copy_from_user(&a, address, sizeof(a))) return -EFAULT;
    if (a.family != 0 && a.family != NET_IPV6) return -EAFNOSUPPORT;
    if (a.family == NET_IPV6) memcpy(out->bytes, a.ip6, 16);
    else *out = addr_v4(a.ip);
    *port = a.port;
    return 0;
}

static bool net_address_to_user(uint64_t address, struct net_addr from, uint16_t port) {
    struct net_address a = { .port = port };
    if (addr_is_v4(from)) {
        a.ip = addr_v4_of(from);
    } else {
        a.family = NET_IPV6;
        memcpy(a.ip6, from.bytes, 16);
    }
    return copy_to_user(address, &a, sizeof(a));
}

int64_t sys_socket(struct interrupt_frame *f) {
    if (ARG1 != SOCKET_TCP && ARG1 != SOCKET_UDP) return -EINVAL;
    if (perm_denied(DENY_NETWORK)) return -EPERM;
    struct socket *s = socket_new((int)ARG1);
    return s == NULL ? -ENOMEM : socket_fd(s);
}

int64_t sys_bind(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    return ARG2 > 65535 ? -EINVAL : socket_bind(file->socket, (uint16_t)ARG2);
}

int64_t sys_listen(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    return file == NULL ? error : socket_listen(file->socket);
}

/* accept(fd, address): wait for a connection, and if `address` is not 0,
   say who it is from there. */
int64_t sys_accept(struct interrupt_frame *f) {
    uint64_t address = ARG2;
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (free_fd(process_current()) < 0) return -EMFILE; /* no room for it: don't take it */
    /* Check where the address goes before taking a connection, so a bad
       pointer fails without using one up. */
    if (address != 0 && !net_address_to_user(address, addr_v4(0), 0)) return -EFAULT;
    struct socket *connection;
    error = socket_accept(file->socket, nonblocking(file), &connection);
    if (error) return error == -EINTR && file->timed ? -EINTR_TIMED : error;
    struct net_addr from;
    uint16_t port;
    socket_name(connection, true, &from, &port);
    int64_t new_fd = socket_fd(connection);
    if (new_fd >= 0 && address != 0 && !net_address_to_user(address, from, port)) {
        close_fd(new_fd);           /* we fail, so the program never learns new_fd */
        return -EFAULT;
    }
    return new_fd;
}

int64_t sys_connect(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    struct net_addr to;
    uint16_t port;
    if (file == NULL) return error;
    error = net_address_from_user(ARG2, &to, &port);
    return error ? error : socket_connect(file->socket, to, port, nonblocking(file));
}

/* Send from the program's memory. A stream goes a page at a time: pages come
   from this CPU's own store, where a bigger buffer would have to be mapped,
   and unmapped on every CPU, for each call. */
int64_t socket_write(const struct open_file *file, uint64_t data, uint64_t length,
                            struct net_addr to, uint16_t port) {
    if (length > PAGE_SIZE && !socket_is_stream(file->socket)) return -EMSGSIZE;
    size_t size = length < PAGE_SIZE ? (length ? length : 1) : PAGE_SIZE;
    void *page = kmalloc(size);
    if (page == NULL) return -ENOMEM;
    uint64_t done = 0;
    int64_t n;
    do {
        size_t part = length - done < size ? length - done : size;
        n = -EFAULT;
        if (!copy_from_user(page, data + done, part)) break;
        n = socket_send(file->socket, page, part, to, port, nonblocking(file), done + part < length);
        if (n > 0) done += n;
    } while (n == (int64_t)size && done < length);
    /* A bad address on the way: what waits for more need not wait any longer. */
    if (n == -EFAULT && done > 0) socket_send(file->socket, page, 0, to, port, true, false);
    kfree(page);
    return done > 0 ? (int64_t)done : n;
}

/* sendto(fd, data, length, address): UDP needs the address, unless it is
   connected. TCP does not look at it. */
int64_t sys_sendto(struct interrupt_frame *f) {
    uint64_t data = ARG2, length = ARG3, address = ARG4;
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    struct net_addr to = addr_v4(0);
    uint16_t port = 0;
    if (file == NULL) return error;
    if (length > IO_MAX) return -EINVAL;
    if (address != 0) {
        error = net_address_from_user(address, &to, &port);
        if (error) return error;
    }
    return socket_write(file, data, length, to, port);
}

/* Receive into the kernel's own buffer, then copy out, as sys_read does
   for files. With `address`, say who sent it there. A page at a time, as
   socket_write. */
int64_t socket_read(const struct open_file *file, uint64_t buffer, uint64_t length,
                           uint64_t address) {
    if (length > IO_MAX) length = IO_MAX;
    if (!user_buffer_ok(buffer, length, true)) return -EFAULT;
    size_t size = length < PAGE_SIZE ? (length ? length : 1) : PAGE_SIZE;
    void *page = kmalloc(size);
    if (page == NULL) return -ENOMEM;
    struct net_addr from = addr_v4(0);
    uint16_t port = 0;
    uint64_t done = 0;
    int64_t n;
    do {
        size_t part = length - done < size ? length - done : size;
        /* Once we have something, only take what else is there. */
        n = socket_receive(file->socket, page, part, &from, &port, done > 0 || nonblocking(file));
        if (n > 0 && !copy_to_user(buffer + done, page, n)) n = -EFAULT;
        if (n > 0) done += n;
    } while (n == (int64_t)size && done < length && socket_is_stream(file->socket));
    kfree(page);
    if (done > 0) n = done;
    else if (n == -EINTR && file->timed) n = -EINTR_TIMED;
    if (n >= 0 && address != 0 && !net_address_to_user(address, from, port)) n = -EFAULT;
    return n;
}

int64_t sys_recvfrom(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    return file == NULL ? error : socket_read(file, ARG2, ARG3, ARG4);
}

int64_t sys_socktimeout(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (ARG2 > 0xFFFFFFFF) return -EINVAL;      /* 49 days */
    socket_set_timeout(file->socket, ARG2);
    file->timed = ARG2 != 0;
    return 0;
}

/* setsockopt(fd, level, option, value, size): every value is an int. */
int64_t sys_setsockopt(struct interrupt_frame *f) {
    int64_t error;
    int value;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (ARG5 != sizeof(value)) return -EINVAL;
    if (!copy_from_user(&value, ARG4, sizeof(value))) return -EFAULT;
    return socket_set_option(file->socket, (int)ARG2, (int)ARG3, value);
}

/* getsockopt(fd, level, option, value, size) */
int64_t sys_getsockopt(struct interrupt_frame *f) {
    int64_t error;
    int value = 0;
    uint32_t size;
    struct open_file *file = get_socket(ARG1, &error);
    if (file == NULL) return error;
    if (!copy_from_user(&size, ARG5, sizeof(size))) return -EFAULT;
    if (size < sizeof(value)) return -EINVAL;
    error = socket_get_option(file->socket, (int)ARG2, (int)ARG3, &value);
    if (error) return error;
    size = sizeof(value);
    return copy_to_user(ARG4, &value, sizeof(value)) && copy_to_user(ARG5, &size, sizeof(size)) ? 0 : -EFAULT;
}

int64_t sys_shutdown(struct interrupt_frame *f) {
    int64_t error;
    struct open_file *file = get_socket(ARG1, &error);
    return file == NULL ? error : socket_shutdown(file->socket, (int)ARG2);
}

static int64_t name_of(uint64_t fd, uint64_t address, bool other) {
    int64_t error;
    struct net_addr name;
    uint16_t port;
    struct open_file *file = get_socket(fd, &error);
    if (file == NULL) return error;
    error = socket_name(file->socket, other, &name, &port);
    if (error) return error;
    return net_address_to_user(address, name, port) ? 0 : -EFAULT;
}

int64_t sys_getsockname(struct interrupt_frame *f) { return name_of(ARG1, ARG2, false); }
int64_t sys_getpeername(struct interrupt_frame *f) { return name_of(ARG1, ARG2, true); }

/* ---- Ping, and the machine's address ----------------------------------------- */

static int64_t ping_to(struct net_addr to, uint64_t ms, uint64_t ttl_address) {
    uint8_t ttl = 0;
    if (perm_denied(DENY_NETWORK)) return -EPERM;
    if (ms == 0 || ms > PING_MAX_MS) return -EINVAL;
    if (addr_is_zero(net_source(to))) return netdev_present() ? -ENOTCONN : -ENODEV;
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
    if (!caps_have(CAP_NETWORK)) return -EPERM;
    if (!netdev_present()) return -ENODEV;
    if (!dhcp_configure()) return -ETIMEDOUT;
    ipv6_solicit();
    dns_save_config();
    return 0;
}

/* net_configure(setup): use this IPv4 address from now on, or DHCP. */
int64_t sys_net_configure(struct interrupt_frame *f) {
    struct net_setup setup;
    if (!caps_have(CAP_NETWORK)) return -EPERM;
    if (!copy_from_user(&setup, ARG1, sizeof(setup))) return -EFAULT;
    if (!netdev_present()) return -ENODEV;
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
