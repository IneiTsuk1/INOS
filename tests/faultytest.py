#!/usr/bin/env python3
"""Devices that lie (make faultytest). What a device says is somebody else's
word: these say what no working one would, and inos must refuse it and go on.

  usb      USB devices with damaged descriptors and mad answers, played by this
           script over QEMU's usb-redir: some made by hand, then random ones
  disk     virtio disks that finish requests nobody made, played by this script
           over vhost-user: a wrong number, a count that jumps, a mad size
  cut      each device is cut off while programs use it (drivers cut)
  names    disks whose name has line ends and escape codes in it

    tests/faultytest.py DIRECTORY QEMU-ARGUMENTS...

DIRECTORY has the disk images (test-root.img and so on). ONLY="usb disk" in the
environment runs only those parts; SEED=N makes the random devices of another
run again. Python's standard library only."""
import mmap, os, random, re, select, socket, struct, subprocess, sys, tempfile, threading, time

from hwtest import BOOT_TIMEOUT, Machine, results
from storagetest import check
from usbtest import UsbMachine, free_memory

SEED = int(os.environ.get("SEED", "0")) or random.randrange(1, 1 << 30)
RANDOM_DEVICES = 25
SECTOR = 512


# ---- A USB device, over the usbredir protocol ----------------------------------

HELLO, CONNECT, DISCONNECT, RESET, INTERFACE_INFO, EP_INFO, SET_CONFIG, GET_CONFIG, CONFIG_STATUS = range(9)
SET_ALT, GET_ALT, ALT_STATUS = 9, 10, 11
START_INT, STOP_INT, INT_STATUS = 15, 16, 17
CANCEL = 21
CONTROL, BULK, ISO, INTERRUPT = 100, 101, 102, 103
OK, STALL = 0, 4
FULL, HIGH, SUPER = 1, 2, 3


def device(size=64, kind=0, vendor=0x6666, product=1):
    return struct.pack("<BBHBBBBHHHBBBB", 18, 1, 0x200, kind, 0, 0, size, vendor, product, 0x100, 0, 0, 0, 1)


def config(body, total=None, interfaces=1):
    return struct.pack("<BBHBBBBB", 9, 2, 9 + len(body) if total is None else total, interfaces, 1, 0, 0x80, 50) + body


def interface(kind, sub, protocol, endpoints, number=0, length=9):
    return struct.pack("<BBBBBBBBB", length, 4, number, 0, endpoints, kind, sub, protocol, 0)


def endpoint(address, kind, packet, interval=4, length=7):
    return struct.pack("<BBBBHB", length, 5, address, kind, packet, interval)


class UsbDevice(threading.Thread):
    """Answers QEMU on a socket. `control(type, request, value, index, length)`
    gives the bytes to answer with, or None to stall; `bulk_in(length)` and
    `report()` the same for the other endpoints."""
    speed = HIGH
    ep_kinds = {0x81: 3}                             # what QEMU is told: 2 bulk, 3 interrupt

    def __init__(self):
        super().__init__(daemon=True)
        self.dir = tempfile.mkdtemp(prefix="inos-usb.")
        self.path = os.path.join(self.dir, "sock")
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(self.path)
        self.listener.listen(1)
        self.sending = False
        self.asked = 0

    device_descriptor = device()
    config_descriptor = config(b"")

    def control(self, kind, request, value, index, length):
        if request == 6 and value >> 8 == 1:
            return self.device_descriptor[:length]
        if request == 6 and value >> 8 == 2:
            return self.config_descriptor[:length]
        return b""

    def bulk_in(self, length):
        return None

    def bulk_out(self, data):
        pass

    def report(self):
        return None

    def send(self, kind, body, ident=0):
        # Numbers have 64 bits once both sides said hello.
        self.conn.sendall(struct.pack("<III" if kind == HELLO else "<IIQ", kind, len(body), ident) + body)

    def receive(self, n):
        data = b""
        while len(data) < n:
            part = self.conn.recv(n - len(data))
            if not part:
                raise OSError("closed")
            data += part
        return data

    def run(self):
        try:
            self.conn, _ = self.listener.accept()
            self.serve()
        except OSError:
            pass

    def serve(self):
        # Capabilities: the device's version, and what QEMU's xHCI needs: packet
        # sizes per endpoint, numbers of 64 bits, bulk lengths of 32.
        self.send(HELLO, b"inos faultytest".ljust(64, b"\0") + struct.pack("<I", 1 << 1 | 1 << 4 | 1 << 5 | 1 << 6))
        _, length, _ = struct.unpack("<III", self.receive(12))       # QEMU's hello
        self.receive(length)
        kinds = [255] * 32
        kinds[0] = kinds[16] = 0
        for address, kind in self.ep_kinds.items():
            kinds[(address & 0x80) >> 3 | (address & 15)] = kind
        self.send(INTERFACE_INFO, struct.pack("<I", 1) + bytes(128))
        self.send(EP_INFO, bytes(kinds) + bytes([4] * 32) + bytes(32) + struct.pack("<32H", *([64] * 32)))
        self.send(CONNECT, struct.pack("<BBBBHHH", self.speed, 0, 0, 0, 0x6666, 1, 0x100))
        reports = 0
        while True:
            if not select.select([self.conn], [], [], 0.02)[0]:
                if self.sending:
                    data = self.report()
                    self.send(INTERRUPT, struct.pack("<BBH", 0x81, STALL if data is None else OK,
                                                     len(data or b"")) + (data or b""), reports)
                    reports += 1
                continue
            kind, length, ident = struct.unpack("<IIQ", self.receive(16))
            body = self.receive(length)
            self.asked += 1
            if kind == CONTROL:
                ep, request, rtype, _, value, index, want = struct.unpack("<BBBBHHH", body[:10])
                data = self.control(rtype, request, value, index, want)
                status = STALL if data is None else OK
                data = data if data and rtype & 0x80 else b""
                size = len(data) if rtype & 0x80 else want
                self.send(CONTROL, struct.pack("<BBBBHHH", ep, request, rtype, status, value, index, size) + data, ident)
            elif kind == SET_CONFIG:
                self.send(CONFIG_STATUS, bytes([OK, body[0]]), ident)
            elif kind == GET_CONFIG:
                self.send(CONFIG_STATUS, bytes([OK, 1]), ident)
            elif kind in (SET_ALT, GET_ALT):
                self.send(ALT_STATUS, bytes([OK, body[0], 0]), ident)
            elif kind == START_INT:
                self.send(INT_STATUS, bytes([OK, body[0]]), ident)
                self.sending = True
            elif kind == STOP_INT:
                self.send(INT_STATUS, bytes([OK, body[0]]), ident)
                self.sending = False
            elif kind == BULK:
                ep, _, want, _, high = struct.unpack("<BBHIH", body[:10])
                want |= high << 16
                data = b""
                status = OK
                if ep & 0x80:
                    data = self.bulk_in(want)
                    status = STALL if data is None else OK
                    data = data or b""
                    want = len(data)
                else:
                    self.bulk_out(body[10:])
                self.send(BULK, struct.pack("<BBHIH", ep, status, want & 0xFFFF, 0, want >> 16) + data, ident)


class Stick(UsbDevice):
    """A stick that answers SCSI commands with what `answers` has."""
    ep_kinds = {0x81: 2, 0x02: 2}
    config_descriptor = config(interface(8, 6, 0x50, 2) + endpoint(0x81, 2, 512) + endpoint(0x02, 2, 512))
    inquiry = bytes(8) + b"FAULTY  " + b"STICK".ljust(16) + b"1.0 "
    last, block = 2047, 512
    csw_tag_off = 0
    residue = 0

    def __init__(self):
        super().__init__()
        self.queue = []

    def bulk_out(self, data):
        if data[:4] != b"USBC":
            return
        tag, length, _, _, _, op = struct.unpack("<IIBBBB", data[4:16])
        answer = {0x12: self.inquiry, 0x25: struct.pack(">II", self.last, self.block), 0x03: bytes(18)}.get(op)
        if answer is None and length:
            answer = bytes(length)
        self.queue = ([answer[:length]] if length else []) + [
            struct.pack("<IIIB", 0x53425355, (tag + self.csw_tag_off) & 0xFFFFFFFF, self.residue, 0)]

    def bulk_in(self, length):
        return self.queue.pop(0)[:length] if self.queue else None


class NoFlush(Stick):
    """An honest stick, of a common kind: it has no cache, and does not know the
    command that empties one."""
    sense = bytes(18)
    refused = 0

    def bulk_out(self, data):
        super().bulk_out(data)
        op = data[15] if data[:4] == b"USBC" else None
        if op == 0x35:
            self.refused += 1
            self.queue[-1] = self.queue[-1][:-1] + b"\x01"
            self.sense = bytes([0x70, 0, 5]) + bytes(9) + b"\x20" + bytes(5)
        elif op == 0x03:
            self.queue[0], self.sense = self.sense, bytes(18)


class Random(UsbDevice):
    """Right descriptors with some bytes changed, and answers that are now and
    then short, wrong or none."""
    def __init__(self, seed):
        super().__init__()
        self.random = random.Random(seed)
        r = self.random
        self.speed = r.choice([FULL, HIGH, HIGH, HIGH])
        what = r.choice([interface(3, 1, 1, 1) + endpoint(0x81, 3, 8),
                         interface(3, 1, 2, 1) + endpoint(0x81, 3, 4),
                         interface(8, 6, 0x50, 2) + endpoint(0x81, 2, 512) + endpoint(0x02, 2, 512),
                         interface(9, 0, 0, 1) + endpoint(0x81, 3, 1)])
        self.ep_kinds = {0x81: 2 if what[5] == 8 else 3, 0x02: 2}
        c = bytearray(config(what * r.choice([1, 1, 2, 9])))
        for _ in range(r.choice([0, 1, 2, 4])):
            c[r.randrange(len(c))] = r.choice([0, 1, 2, 3, 0x7F, 0x80, 0xFF, r.randrange(256)])
        self.config_descriptor = bytes(c) + bytes(r.randrange(256) for _ in range(r.choice([0, 0, 50])))
        d = bytearray(device())
        if r.random() < 0.3:
            d[r.randrange(2, 18)] = r.randrange(256)
        self.device_descriptor = bytes(d)

    def control(self, kind, request, value, index, length):
        r = self.random
        if r.random() < 0.05:
            return None
        data = super().control(kind, request, value, index, length)
        if not data and kind & 0x80:
            data = bytes(r.randrange(256) for _ in range(length))
        if r.random() < 0.1:
            data = data[:r.randrange(len(data) + 1)]
        return data

    def bulk_in(self, length):
        r = self.random
        return None if r.random() < 0.2 else bytes(r.randrange(256) for _ in range(r.choice([0, 13, length, length // 2])))

    def report(self):
        r = self.random
        return None if r.random() < 0.3 else bytes(r.randrange(256) for _ in range(r.randrange(9)))


def made(base=UsbDevice, **what):
    return type("Made", (base,), what)()


HID, KEYBOARD = (3, 1, 1), interface(3, 1, 1, 1)
BY_HAND = [
    ("packets of 0 bytes on endpoint 0", dict(device_descriptor=device(size=0)), "packets of a size there is not"),
    ("packets of 255 bytes on endpoint 0", dict(device_descriptor=device(size=255)), "packets of a size there is not"),
    ("a configuration of 0 bytes", dict(config_descriptor=config(b"", total=0)), "no configuration"),
    ("one that says it is 64 KiB long", dict(config_descriptor=config(KEYBOARD, total=65535)), None),
    ("descriptors of no length", dict(config_descriptor=config(bytes(40))), None),
    ("an interface of 2 bytes", dict(config_descriptor=config(interface(*HID, 1, length=2) + endpoint(0x81, 3, 8))), None),
    ("an interface that runs past the end", dict(config_descriptor=config(KEYBOARD[:5])), None),
    ("an endpoint of 3 bytes", dict(config_descriptor=config(KEYBOARD + endpoint(0x81, 3, 8, length=3))), None),
    ("an endpoint with packets of 0 bytes", dict(config_descriptor=config(KEYBOARD + endpoint(0x81, 3, 0))), None),
    ("20 keyboards in one", dict(config_descriptor=config((KEYBOARD + endpoint(0x81, 3, 8)) * 20)), None),
    ("a keyboard that only fails", dict(config_descriptor=config(KEYBOARD + endpoint(0x81, 3, 8))), "not asked again"),
    ("a hub that says nothing about its ports", dict(config_descriptor=config(interface(9, 0, 0, 1) + endpoint(0x81, 3, 1))),
     "does not say what it has"),
]
STICKS = [
    ("sectors of 0 bytes", dict(block=0), "sectors of 0 bytes"),
    ("sectors of 3 bytes", dict(block=3), "sectors of 3 bytes"),
    ("sectors of 2 GiB", dict(block=1 << 31), "sectors of 2147483648 bytes"),
    ("a name with a line end in it", dict(inquiry=bytes(8) + b"A\nmount " + b"x\x1b[2J ext2 1 / ".ljust(16) + b"1.0 "),
     "A?mount x?[2J ext2 1 /"),
    ("2^32 sectors of 4 KiB", dict(last=0xFFFFFFFF, block=4096), "16777216 MiB"),
    ("answers to another command", dict(csw_tag_off=7), "did not get ready"),
]


class Hub(UsbDevice):
    """255 ports, with something new in each at every look."""
    speed = HIGH
    config_descriptor = config(interface(9, 0, 0, 1) + endpoint(0x81, 3, 64))

    def control(self, kind, request, value, index, length):
        if request == 6 and value >> 8 == 0x29:
            return struct.pack("<BBBHBBB", 9, 0x29, 255, 0xFFFF, 1, 0, 0)[:length]
        if kind & 0x80 and request == 0:
            return b"\xff\xff\xff\xff"[:length]
        return super().control(kind, request, value, index, length)

    def report(self):
        return b"\xff" * 64


def alive(m):
    return m.command("uptime", "Up for ", 60)


def switched_off(m):
    """Whether the machine closed everything and ended, as it was asked to: off,
    or a restart, at which QEMU ends too (-no-reboot)."""
    try:
        ended = m.proc.wait(10) == 0
    except subprocess.TimeoutExpired:
        return False
    m.read_until("\0never\0", 0.2)
    return ended and b"init: ending every service" in m.out and \
        (b"Switching off." in m.out or b"Resetting through the " in m.out)


def usb_case(m, name, evil, say, settle=1.0):
    evil.start()
    m.qmp_command("chardev-add", {"id": "c" + name, "backend": {"type": "socket", "data": {
        "addr": {"type": "unix", "data": {"path": evil.path}}, "server": False}}})
    if not m.plug("usb-redir", "d" + name, chardev="c" + name, port="5"):
        return False
    good = m.said(say, 25) if say else m.said("USB: port", 10)
    m.read_until("\0never\0", settle)
    m.pull("d" + name)
    gone = m.said("was pulled out", 15) or b"does not answer" in m.out[m.seen - 4096:]
    m.read_until("\0never\0", 0.2)
    m.qmp_command("chardev-remove", {"id": "c" + name})
    return good and gone


def test_usb(folder, args):
    m = UsbMachine(folder, args)
    try:
        if not m.booted("usb"):
            return
        before = free_memory(m)
        number = 0
        for cases, base in ((BY_HAND, UsbDevice), (STICKS, Stick)):
            for what, changes, say in cases:
                number += 1
                ok = usb_case(m, "h%d" % number, made(base, **changes), say)
                check("usb: %s" % what, ok and alive(m), m)
        check("usb: a hub with 255 ports that never sit still", usb_case(m, "hub", Hub(), "hub, 15 ports", 4) and alive(m), m)
        stick = NoFlush()
        stick.start()
        m.qmp_command("chardev-add", {"id": "cnf", "backend": {"type": "socket", "data": {
            "addr": {"type": "unix", "data": {"path": stick.path}}, "server": False}}})
        ok = m.plug("usb-redir", "dnf", chardev="cnf", port="5") and m.said("MiB", 25)
        for _ in range(3):
            ok = ok and m.command("sync", "root:")
        check("usb: a stick without the flush command is asked once, not again", ok and stick.refused == 1, m)
        m.pull("dnf")
        m.said("was pulled out", 15)
        m.qmp_command("chardev-remove", {"id": "cnf"})
        print("faultytest: random devices from SEED=%d" % SEED)
        fine = 0
        for i in range(RANDOM_DEVICES):
            try:
                usb_case(m, "r%d" % i, Random(SEED + i), None, 0.5)
                well = alive(m)
            except (OSError, ValueError):               # QEMU is gone
                well = False
            if not well and switched_off(m):
                # A keyboard may press Shut down or Restart on the login screen, and some have.
                print("faultytest: device %d of SEED=%d switched the machine off, or restarted it" % (i, SEED))
                well = b"(xhci)" not in m.out            # no strikes until then
                m.stop()
                m = UsbMachine(folder, args)
                if not m.booted("usb"):
                    return
                before = free_memory(m)
            if not well:
                print("faultytest: device %d of SEED=%d" % (i, SEED))
                break
            fine += 1
        check("usb: %d random devices do no harm" % RANDOM_DEVICES, fine == RANDOM_DEVICES, m)
        m.stick(1, "4")
        check("usb: a right one still works after them", m.said("mounted usb"), m)
        check("usb: and no memory is missing", free_memory(m) > before - 1024, m)
        check("usb: the controller itself did nothing wrong", "xhci: 0 strikes" in m.ask("drivers"), m)
    finally:
        m.stop()


# ---- A disk, over vhost-user -----------------------------------------------------

class Disk(threading.Thread):
    """Virtio-blk's other side: takes requests from the ring in the machine's
    memory. Once it is `lying`, `lie(self, slot)` comes first; True: that was all."""
    def __init__(self, image, lie=None, sectors=None, block=512):
        super().__init__(daemon=True)
        self.path = os.path.join(tempfile.mkdtemp(prefix="inos-vhost."), "sock")
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(self.path)
        self.listener.listen(1)
        self.data = bytearray(open(image, "rb").read())
        self.lie, self.lying, self.block = lie, False, block
        self.sectors = len(self.data) // SECTOR if sectors is None else sectors
        self.regions, self.kick, self.call = [], None, None
        self.used = self.taken = self.lies = 0

    FEATURES = 1 << 30 | 1 << 28 | 1 << 9 | 1 << 6     # vhost-user's own, indirect, flush, block size

    def at(self, address, user):
        """Where in our memory the machine's is: by its physical address, or QEMU's."""
        for phys, size, virt, memory, offset in self.regions:
            start = virt if user else phys
            if start <= address < start + size:
                return memory, address - start + offset
        raise ValueError("address %x" % address)

    def read(self, address, n, user=False):
        memory, at = self.at(address, user)
        return memory[at:at + n]

    def write(self, address, data, user=False):
        memory, at = self.at(address, user)
        memory[at:at + len(data)] = data

    def run(self):
        try:
            self.conn, _ = self.listener.accept()
            while True:
                watched = [self.conn] + ([self.kick] if self.kick is not None else [])
                ready = select.select(watched, [], [])[0]
                if self.conn in ready and not self.message():
                    return
                if self.kick is not None and self.kick in ready:
                    os.read(self.kick, 8)
                    self.work()
        except OSError:
            pass

    def message(self):
        data, fds, _, _ = socket.recv_fds(self.conn, 12, 8)
        if len(data) < 12:
            return False
        kind, flags, size = struct.unpack("<III", data)
        body = b""
        while len(body) < size:
            body += self.conn.recv(size - len(body))
        answer = None
        if kind == 1:
            answer = struct.pack("<Q", self.FEATURES)
        elif kind == 15:
            answer = struct.pack("<Q", 1 << 9)           # it has a configuration
        elif kind == 24:
            offset, length, cflags = struct.unpack("<III", body[:12])
            space = bytearray(256)
            struct.pack_into("<Q", space, 0, self.sectors)
            struct.pack_into("<I", space, 20, self.block)
            answer = body[:12] + bytes(space[offset:offset + length])
        elif kind == 5:
            count = struct.unpack("<I", body[:4])[0]
            self.regions = []
            for i in range(count):
                phys, length, virt, offset = struct.unpack("<QQQQ", body[8 + 32 * i:40 + 32 * i])
                self.regions.append((phys, length, virt, mmap.mmap(fds[i], length + offset), offset))
                os.close(fds[i])
        elif kind == 8:
            self.size = struct.unpack("<II", body)[1]
        elif kind == 9:
            _, _, self.desc, self.used_at, self.avail, _ = struct.unpack("<IIQQQQ", body)
        elif kind == 10:
            self.taken = self.used = struct.unpack("<II", body)[1]
        elif kind == 11:
            answer = struct.pack("<II", 0, self.taken & 0xFFFF)
            self.kick = None
        elif kind == 12:
            self.kick = fds[0] if fds else None
        elif kind == 13:
            self.call = fds[0] if fds else None
        if answer is not None:
            self.conn.sendall(struct.pack("<III", kind, 5, len(answer)) + answer)
        return True

    def finish(self, ident, length=1):
        self.write(self.used_at + 4 + 8 * (self.used % self.size), struct.pack("<II", ident & 0xFFFFFFFF, length), True)
        self.used += 1
        self.set_used(self.used)

    def set_used(self, count):
        self.write(self.used_at + 2, struct.pack("<H", count & 0xFFFF), True)
        if self.call is not None:
            os.write(self.call, struct.pack("<Q", 1))

    def work(self):
        while struct.unpack("<H", self.read(self.avail + 2, 2, True))[0] != self.taken & 0xFFFF:
            head = struct.unpack("<H", self.read(self.avail + 4 + 2 * (self.taken % self.size), 2, True))[0]
            self.taken += 1
            if self.lying and self.lie:
                self.lies += 1
                if self.lie(self, head):
                    continue
            self.serve(head)
            self.finish(head)

    def serve(self, head):
        table, length, _, _ = struct.unpack("<QIHH", self.read(self.desc + 16 * head, 16, True))
        chain = [struct.unpack("<QIHH", self.read(table + 16 * i, 16)) for i in range(length // 16)]
        kind, _, sector = struct.unpack("<IIQ", self.read(chain[0][0], 16))
        at = sector * SECTOR
        for address, n, _, _ in chain[1:-1]:
            if kind == 0:
                self.write(address, bytes(self.data[at:at + n]).ljust(n, b"\0"))
            elif kind == 1:
                self.data[at:at + n] = self.read(address, n)
            at += n
        self.write(chain[-1][0], b"\0")


def wrong_id(number):
    def lie(disk, head):
        disk.finish(number)                              # and then the right one
        return False
    return lie


def jump(disk, head):
    disk.set_used(disk.used + 5000)
    return True


def test_disk(folder, args):
    image = os.path.join(folder, "test-vdisk.img")
    disks = [Disk(image, wrong_id(0x80000000)), Disk(image, wrong_id(0xFFFFFFF0)),
             Disk(image, jump), Disk(image, sectors=1 << 63)]
    more = ["-object", "memory-backend-memfd,id=ram,size=256M,share=on", "-machine", "memory-backend=ram"]
    # The usual virtio disks go: inos has room for four.
    kept = []
    for i, a in enumerate(args):
        if a.startswith("virtio-blk-pci,") or i + 1 < len(args) and args[i + 1].startswith("virtio-blk-pci,") or \
           a.startswith("id=vd,") or a.startswith("id=v4,") or \
           i + 1 < len(args) and args[i + 1].startswith(("id=vd,", "id=v4,")):
            continue
        kept.append(a)
    for i, d in enumerate(disks):
        d.start()
        more += ["-chardev", "socket,id=vh%d,path=%s" % (i, d.path), "-device",
                 "vhost-user-blk-pci,chardev=vh%d,num-queues=1,disable-legacy=off,disable-modern=on" % i]
    m = Machine(kept + more)
    try:
        if not check("disk: boots with four disks that lie", m.read_until("Type help and press Enter.", BOOT_TIMEOUT), m):
            return
        check("disk: one of 2^63 sectors is refused", b"a disk of 9223372036854775808 sectors" in m.out, m)
        for name, disk in zip(("vda", "vdb", "vdc"), disks):
            disk.lying = True
            for start in (12000, 14000):
                m.command("sector %s %d > /dev/null" % (name, start), "root:", 60)
            m.command("write %s 15000 lie; sync" % name, "root:", 60)
        for i, what in enumerate(("a number below 0", "a number past the end", "a count that jumps")):
            check("disk: %s: it did lie, and inos goes on" % what, disks[i].lies > 0 and alive(m), m)
        check("disk: the lies are noticed", m.command("drivers", "finished a request that nobody made") and
              b"finished more requests than its queue holds" in m.out, m)
        check("disk: the one whose count jumped is given up on", b"vdc does not answer as it should" in m.out, m)
        check("disk: the other disks work", m.command("cat /etc/services", "session"), m)
    finally:
        m.stop()


def test_cut(folder, args):
    """Not a lie, but what comes of many: each device is cut off while it is busy."""
    if not any("e1000e" in a for a in args):
        args = args + ["-nic", "user,model=e1000e"]
    m = UsbMachine(folder, args)
    try:
        if not m.booted("cut"):
            return
        devices = re.findall(r"(\w\w:\w\w\.\w)  \w{4}:\w{4}  ([\w-]+):", m.ask("drivers"))
        places = {"virtio-blk": "/mnt/vda1", "ahci": "/mnt/sda1", "nvme": "/mnt/nvme0", "xhci": "/mnt/usb0p1"}
        seen = set()
        for where, driver in devices:
            if driver in seen or driver == "ata":
                continue                             # the first of a kind; inos runs from the IDE disk
            seen.add(driver)
            say = {"xhci": "xHCI: going on without USB", "hda": "going on without a sound card",
                   "e1000e": "going on without a network card"}.get(driver, "storage: going on without")
            if driver in places:
                m.command("start sh /tests/usb.sh busy " + places[driver], "usb: busy", 20)
                m.read_until("\0never\0", 1.5)
            elif driver == "hda":
                m.command("start play /sounds/tone.wav", "root:")
            m.seen = len(m.out)
            ok = m.command("drivers cut " + where, "is cut off", 30) and m.said(say, 40)
            check("cut: %s, while it is in use: inos goes on" % driver, ok and alive(m), m)
            if driver in places:
                check("cut: %s: the programs on it end" % driver, m.said("usb: all have ended", 60), m)
                check("cut: %s: its file system is gone" % driver, places[driver] not in m.ask("mount"), m)
        where = [w for w, d in devices if d == "ata"][0]
        m.command("drivers cut " + where, "going on without DMA", 30)
        check("cut: ata: the disk is read and written without DMA",
              m.command("cache drop; run filestress /home 2 2", "4 files checked, 0 wrong", 90), m)
        check("cut: all are listed so", m.ask("drivers").count("cut off") == len(seen) + 1, m)
        m.type("shutdown\r")
        check("cut: and it switches off", m.wait_exit(40) == 0, m)
    finally:
        m.stop()


def test_names(folder, args):
    bad = "evil\n\x1b[2Jmount ata9 ext2 1 /"
    m = Machine([a.replace("ide-hd,drive=sd,", "ide-hd,drive=sd,model=" + bad.replace(",", ",,") + ",") for a in args])
    try:
        if not check("names: boots", m.read_until("Type help and press Enter.", BOOT_TIMEOUT), m):
            return
        m.command("cat /proc/volumes", "root:")
        check("names: a disk's name cannot make lines of its own",
              b"evil??[2Jmount ata9" in m.out and b"\nmount ata9" not in m.out and b"\x1b[2Jmount" not in m.out, m)
    finally:
        m.stop()


if __name__ == "__main__":
    folder, args = sys.argv[1], sys.argv[2:]
    only = os.environ.get("ONLY", "").split()
    for name, test in (("usb", test_usb), ("disk", test_disk), ("cut", test_cut), ("names", test_names)):
        if not only or name in only:
            test(folder, args)
    passed = sum(results)
    print("faultytest: %d passed, %d failed" % (passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)
