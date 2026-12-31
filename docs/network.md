# The network stack

From the bottom up:

```
 card                 e1000e.c (+ msix.c)          loopback.c (127.0.0.0/8, ::1)
                             |                      |
                        netdev.c                    |
                             \                      /
 packets                      packet.c  (2 KiB buffers that every layer shares)
                                         |
 Ethernet              net.c  (frames, the net threads)     neighbour.c (ARP and NDP)
                          /                        \
 addresses             ip.c (IPv4, ICMP)        ipv6.c (IPv6, ICMPv6, SLAAC)
                          \                        /
 ports                 udp.c                 tcp.c (+ tcp_buffer.c)
                         |      \               |
 services              dhcp.c   dns.c           |
                                         |
 callers              socket.c (system calls), the shell (cmd_net.c)
```

`struct net_addr` holds an address of either kind in 16 bytes; an IPv4 one is
`::ffff:a.b.c.d`. So UDP, TCP and the sockets have one path for both.

## Packets (`packet.h`)

A packet is 2 KiB, header and data together, two in a page, and each CPU has a
few of its own. Data goes into it once. Each layer puts its header in front
(`packet_push`) and hands the packet on, and the card reads it from where it
lies. When it is sent, the driver frees it.

- **Every call that sends takes the packet over**, also when it fails.
- Sending never waits. A packet for a machine whose MAC address is not known
  yet is kept by `neighbour.c` until the answer comes. That lets TCP send with
  the connection's lock held, so its segments leave in order.
- `net_checksum` only notes where a checksum belongs. The card fills it in, or
  `packet_finish_checksum` for a card that cannot. The loopback interface does
  not need one.

## The card (`netdev.h`, `e1000e.c`)

- The stack does not know which card there is: a driver fills in a `struct netdev` with its
  operations and calls `netdev_add` ([drivers.md](drivers.md)). There can be one card.
- Two receive queues, each with an MSI-X interrupt and a thread. The card picks
  the queue from the addresses and ports (RSS), so one connection stays in order.
- An interrupt masks itself; its thread takes frames until there are none, and
  then lets it come again. The card waits at least 20 µs between two (EITR).
- `ifconfig` in the kernel's shell shows the frames and interrupts of each queue, and how
  many checksums were left to the card.

## Addresses

- **IPv4:** DHCP at boot. A thread renews the lease from half of it on, asks any
  server from 7/8 on, and gives the address up at the end. `dhcp renew` does it now.
- **A fixed address:** `ifconfig -s 192.168.1.20 255.255.255.0 192.168.1.1 192.168.1.1`
  uses it and saves it in `/etc/network`; `ifconfig -s dhcp` goes back. The file
  has one line: `dhcp`, or `static ADDRESS NETMASK [GATEWAY [DNS]]`.
- **IPv6:** a link-local address at once, and one from the router's prefix (SLAAC),
  each checked to be unused first. The router and the DNS server come from the router's
  advertisement. The address contains the card's MAC; there are no
  temporary ones (RFC 8981).
- `arp` lists the neighbours of both kinds, from `/proc/neighbours`.

A program that looks a name up gets the IPv4 address if there is one.

## TCP (`tcp.c`)

- Up to 252 KiB in flight each way (window scaling, RFC 7323), where it was
  64 KiB at most. Buffers grow page by page and shrink again.
- Timestamps, for round trips and against old segments (PAWS).
- SACK (RFC 2018, 6675): only what is missing is sent again.
- First sequence numbers from a clock and a keyed hash (RFC 6528), so a port can be used
  again at once and nobody can guess them.
- 256 connections. When all are taken, the oldest in TIME_WAIT makes room.
- `connect` waits up to 8 s: its SYN goes out at 0, 1, 3 and 7 s, so a few lost packets do not make it fail.
- A thread that waits is woken by what it waits for; so is `poll`.

`badline 3 3` in the kernel's shell makes the loopback interface lose 3 % of
its packets and let 3 % overtake others; `badline` ends that.

## Sockets, for programs

The calls keep their own shapes (`user/lib/libc/inos.h`), with `struct net_address`
for an address and a port. For IPv6, `family` is `NET_IPV6` and `ip6` has the address.

- **Non-blocking:** `fcntl(s, F_SETFL, O_NONBLOCK)`. Calls that would wait
  fail with `EAGAIN`. `connect` fails with `EINPROGRESS`; then `poll` for
  `POLLOUT`, and `getsockopt(SO_ERROR)` says how it went.
- **`poll`:** `POLLIN` for data, the end, or a connection to accept;
  `POLLOUT` when at least half of the send buffer is free; `POLLERR` when the
  connection broke.
- **Options:** `SO_BROADCAST` (without it, a broadcast fails with `EACCES`),
  `SO_ERROR`, `SO_TYPE`, `TCP_NODELAY`.
- `shutdown(s, SHUT_WR)` ends our side; the other can still send.
- A UDP socket that is connected hears only the other end, and can use `read` and `write`.
- A listening socket takes IPv4 and IPv6 alike.

## Programs

`httpload`, `netbench` and `nettest` are only on the test disk (`make run TESTS=1`).

| Program | What it does |
| --- | --- |
| `httpd` | Serves `/www` on port 80 to 48 clients at once, with keep-alive; small files stay in memory. `service start httpd` |
| `httpload [-c N] [-t S] [-1] HOST PORT PATH` | Asks for one page over N connections for S seconds, and counts the answers per second |
| `netbench [-t S] [HOST]` | TCP speed both ways and the time of a round trip, on this machine or to one that runs `netbench -s` |
| `netstat`, `arp`, `ifconfig` | Connections and ports, neighbours, addresses |
| `nettest` | The checks in the self-test |

## Two machines

Two QEMUs on one wire, with different MAC addresses and ports the other way round
in the second:

```
qemu-system-x86_64 -M q35 -m 256M -cdrom myos.iso -boot d ... \
  -netdev dgram,id=n,local.type=inet,local.host=127.0.0.1,local.port=9101,remote.type=inet,remote.host=127.0.0.1,remote.port=9102 \
  -device e1000e,netdev=n,mac=52:54:00:00:00:0a
```

Give one `ifconfig 10.9.0.1 255.255.255.0` and the other `10.9.0.2`, or use
the link-local IPv6 addresses. Then `netbench -s` on one and `netbench 10.9.0.1` on the other.

## Not there

Fragments of IP packets, temporary IPv6 addresses, DHCPv6, `struct sockaddr`
and the other POSIX shapes, and segmentation by the card (TSO).
