#!/usr/bin/env python3
"""USB devices that come and go while inos runs, and hubs (item 52; make
usbtest). QEMU plugs them in and pulls them out (QMP device_add, device_del).

  stick    one that comes later is mounted; one that is unmounted first loses
           nothing; one that is pulled out while files on it are open, mapped
           and written does no harm, is checked when it comes back, and leaves
           no memory behind
  input    a keyboard that comes later types; a key held on one that is pulled
           out is let go
  hubs     devices behind a hub, and behind a hub behind it, at boot and later;
           pulling out a hub takes everything behind it along
  desktop  Files shows a stick while it is there

    tests/usbtest.py DIRECTORY QEMU-ARGUMENTS...

DIRECTORY has the disk images (test-root.img and so on). Python's standard
library only."""
import os, random, re, sys, time

from hwtest import BOOT_TIMEOUT, Machine, results
from storagetest import Disk, check

STICKS = ("test-stick1.img", "test-stick2.img")
PULLS = 8                                            # of a stick that is busy
# QEMU counts the USB 2 ports from 1, and inos after the USB 3 ones: p2=8,p3=8.
FIRST_USB2 = 8


class UsbMachine(Machine):
    def __init__(self, folder, args, more=()):
        wide = [a.replace("qemu-xhci,id=xhci", "qemu-xhci,id=xhci,p2=8,p3=8") for a in args]
        for i, name in enumerate(STICKS):
            wide += ["-blockdev", "driver=raw,node-name=stick%d,file.driver=file,file.filename=%s"
                     % (i + 1, os.path.join(folder, name))]
        super().__init__(wide + list(more))
        self.seen = 0

    def plug(self, driver, name, **more):
        """Plug it in; True if QEMU did. What inos says from now on: said()."""
        self.seen = len(self.out)
        for _ in range(50):                          # QEMU still has the last one of that name for a moment
            reply = self.qmp_command("device_add", dict(more, driver=driver, id=name, bus="xhci.0"))
            if "return" in reply:
                return True
            time.sleep(0.05)
        print("usbtest: QEMU: %s" % reply["error"]["desc"])
        return False

    def stick(self, number, port, name="st"):
        return self.plug("usb-storage", name, drive="stick%d" % number, port=port)

    def pull(self, name):
        self.seen = len(self.out)
        reply = self.qmp_command("device_del", {"id": name})
        if "error" in reply:
            print("usbtest: QEMU: %s" % reply["error"]["desc"])

    def said(self, text, timeout=20):
        return self.read_until(text, timeout, self.seen)

    def ask(self, line):
        """What a command prints."""
        self.type("\r")
        self.read_until("\0never\0", 0.3)
        start = len(self.out)
        self.type(line + "; echo the end\r")
        self.read_until("\nthe end", 30, start)
        text = self.out[start:].decode(errors="replace")
        return text[text.rfind("\x1b[K"):]           # after the line as it was typed

    def booted(self, what):
        return check("%s: boots to the shell" % what, self.read_until("Type help and press Enter.", BOOT_TIMEOUT), self)


def free_memory(m):
    """In kB, with what the disk cache and the journals keep. The desktop is
    still starting for a while, and ended programs go a little later."""
    best = 0
    for _ in range(6):
        text = m.ask("cat /proc/meminfo")
        best = max(best, sum(int(v) for v in re.findall(r"(?:MemFree|DiskCache|Journals): +(\d+) kB", text)))
        time.sleep(0.5)
    return best


def test_stick(folder, args):
    m = UsbMachine(folder, args)
    try:
        if not m.booted("stick"):
            return
        m.ask("start devices -w disk")
        m.stick(1, "4")
        check("stick: one that is plugged in is mounted", m.said("mounted usb1p1 at /mnt/usb1p1"), m)
        # Before anything is typed: the shell writes to the same console, in between.
        check("stick: a program that watches the devices hears of it", m.said("usb1     ready"), m)
        check("stick: its files are there", "found on an extra disk" in m.ask("cat /mnt/usb1p1/hello.txt"), m)
        m.ask("save /mnt/usb1p1/new.txt written before it went")
        check("stick: unmount it first", "Unmounted" in m.ask("umount /mnt/usb1p1"), m)
        m.pull("st")
        check("stick: then pull it out", m.said("was pulled out"), m)
        check("stick: nothing was lost, so nothing is said", b"may be lost" not in m.out, m)
        check("stick: the disk is gone", "usb1" not in m.ask("disk") + m.ask("cat /proc/volumes"), m)
        code, said = Disk(folder, STICKS[0]).fsck("-n")
        check("stick: e2fsck finds nothing wrong on it", code == 0) or print(said)

        # Files that are open, and a change that did not reach it.
        m.stick(1, "4")
        check("stick: it is mounted when it comes back", m.said("mounted usb1p1 at /mnt/usb1p1") and
              b"not cleanly" not in m.out[m.seen:], m)
        check("stick: with what was written", "before it went" in m.ask("cat /mnt/usb1p1/new.txt"), m)
        m.type("run sh /tests/usb.sh hold /mnt/usb1p1/new.txt\r")
        time.sleep(2)
        m.pull("st")
        check("stick: pulled out with a file open", m.said("its last changes may be lost"), m)
        check("stick: the program with the file goes on, and gets an error", m.said("usb: an open file fails"), m)
        check("stick: the mount is gone", "usb1" not in m.ask("mount"), m)
        # A program that says it is root's: on a stick it is not, on another disk it is.
        m.stick(1, "4")
        m.said("mounted usb1p1 at /mnt/usb1p1")
        check("stick: a set-user-id program on it stays its user's",
              "runs as root" in m.ask("run sh /tests/usb.sh ids /home") and
              "runs as guest" in m.ask("run sh /tests/usb.sh ids /mnt/usb1p1"), m)
        m.pull("st")
        m.said("was pulled out")
        # Another stick in its place, under the same name, is another disk.
        m.stick(2, "4")
        check("stick: another one takes its name", m.said("mounted usb1p1 at /mnt/usb1p1"), m)
        text = m.ask("ls /mnt/usb1p1")
        check("stick: and shows its own files, not the first one's", "hello.txt" in text and "new.txt" not in text, m)
        m.stick(1, "5", "both")
        check("stick: two at once", m.said("mounted usb2p1 at /mnt/usb2p1") and
              "before it went" in m.ask("cat /mnt/usb2p1/new.txt"), m)
        m.pull("both")
        m.said("was pulled out")
        m.pull("st")
        m.said("was pulled out")

        # Pulled out in the middle of everything.
        before = 0
        for i in range(PULLS):
            m.stick(1, "4")
            if not check("stick %d: mounted" % i, m.said("mounted usb1p1 at /mnt/usb1p1", 40), m):
                return
            m.type("run sh /tests/usb.sh busy /mnt/usb1p1\r")
            m.said("usb: busy")
            time.sleep(random.uniform(0.3, 2.5))
            m.pull("st")
            check("stick %d: pulled out while it is written" % i, m.said("USB: port 4: 46f4:1 was pulled out", 40), m)
            if not check("stick %d: the programs on it end" % i, m.said("usb: all have ended", 60), m):
                return
            if i == 1:
                before = free_memory(m)              # what is made once is there now
        after = free_memory(m)
        check("stick: no memory is missing (%d kB before, %d after)" % (before, after), after > before - 300, m)
        for i in range(30):                          # in and out, faster than inos can look
            m.stick(2, "4")
            time.sleep(random.uniform(0, 0.4))
            m.pull("st")
            time.sleep(random.uniform(0, 0.1))
        m.stick(2, "4")
        check("stick: in and out 30 times, and it still works", m.said("mounted usb1p1 at /mnt/usb1p1", 60) and
              "found on an extra disk" in m.ask("cat /mnt/usb1p1/hello.txt"), m)
        check("stick: the other disks had no error", "failed 0" in m.ask("disk | grep nvme0") and
              "found on" in m.ask("cat /mnt/usb0p1/hello.txt"), m)
        m.type("shutdown\r")
        check("stick: the machine switches off", m.wait_exit() == 0, m)
        code, said = Disk(folder, STICKS[0]).fsck("-y")
        check("stick: e2fsck can repair the one that was pulled out", code in (0, 1)) or print(said)
        code, said = Disk(folder, STICKS[1]).fsck("-n")
        check("stick: the one that was there at the end is clean", code == 0) or print(said)
    finally:
        m.stop()


def reports(m, kind, port):
    found = re.search(r"%s on port %s: (\d+) reports" % (kind, re.escape(port)), m.ask("usb"))
    return int(found.group(1)) if found else -1


def test_input(folder, args):
    m = UsbMachine(folder, args)
    try:
        if not m.booted("input"):
            return
        m.command("desktop", "The desktop has ended.")       # the keys are for the shell
        time.sleep(0.5)
        m.pull("ukbd")
        check("input: the keyboard is pulled out", m.said("was pulled out"), m)
        check("input: usb does not list it", "keyboard" not in m.ask("usb"), m)
        m.plug("usb-kbd", "k2", port="4")
        check("input: another one is found", m.said("port %d: keyboard" % (FIRST_USB2 + 4)), m)
        time.sleep(0.5)
        start = len(m.out)
        m.usb_type("echo new keys\n")
        check("input: it types", m.read_until("\nnew keys", 20, start), m)
        # Hold a key down: it repeats, until the keyboard goes.
        m.qmp_command("input-send-event", {"events": [{"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": "z"}}}]})
        time.sleep(1.5)
        m.pull("k2")
        m.said("was pulled out")
        m.read_until("\0never\0", 0.5)
        size = len(m.out)
        m.read_until("\0never\0", 1)
        check("input: a key that was held is let go", b"zz" in m.out and len(m.out) == size, m)
        for _ in range(200):
            m.type("\b")
        m.pull("umouse")
        m.said("was pulled out")
        m.plug("usb-mouse", "m2", port="4")
        check("input: another mouse is found", m.said("port %d: mouse" % (FIRST_USB2 + 4)), m)
        time.sleep(0.5)
        for _ in range(5):
            m.qmp_command("input-send-event", {"events": [{"type": "rel", "data": {"axis": "x", "value": 20}}]})
            time.sleep(0.05)
        check("input: and it moves", reports(m, "mouse", str(FIRST_USB2 + 4)) > 0, m)
    finally:
        m.stop()


def test_hubs(folder, args):
    # At boot: a hub with a hub, and a stick and a keyboard behind that.
    more = ["-device", "usb-hub,bus=xhci.0,id=h1,port=4", "-device", "usb-hub,bus=xhci.0,id=h2,port=4.2",
            "-device", "usb-storage,bus=xhci.0,id=cold,drive=stick1,port=4.2.3", "-device", "usb-kbd,bus=xhci.0,id=k2,port=4.2.1"]
    m = UsbMachine(folder, args, more)
    top = str(FIRST_USB2 + 4)
    try:
        if not m.booted("hubs"):
            return
        text = m.ask("usb")
        check("hubs: two hubs are there at boot", "hub on port %s:" % top in text and "hub on port %s.2:" % top in text, m)
        check("hubs: a stick behind them is mounted", "usb1p1" in m.ask("mount") and "usb1 on port %s.2.3" % top in text and
              "found on an extra disk" in m.ask("cat /mnt/usb1p1/hello.txt"), m)
        m.command("desktop", "The desktop has ended.")
        time.sleep(0.5)
        start = len(m.out)
        m.usb_type("echo far keys\n")
        check("hubs: typing on a keyboard behind them", m.read_until("\nfar keys", 20, start), m)
        # Later.
        m.stick(2, "4.5")
        check("hubs: a stick that is plugged into a hub is mounted", m.said("mounted usb2p1 at /mnt/usb2p1"), m)
        m.ask("umount /mnt/usb2p1")
        m.pull("st")
        check("hubs: and pulled out of it", m.said("port %s.5: 46f4:1 was pulled out" % top), m)
        m.type("run sh /tests/usb.sh busy /mnt/usb1p1\r")
        m.said("usb: busy")
        time.sleep(1)
        m.pull("h1")
        check("hubs: a hub that is pulled out takes all behind it along",
              m.said("port %s: 409:55aa was pulled out" % top) and m.said("usb: all have ended", 60), m)
        text = m.ask("usb") + m.ask("mount")
        check("hubs: nothing of them is left", "hub" not in text and "usb1" not in text and "port %s." % top not in text, m)
        # The same, all of it later, five hubs deep: the most there can be.
        path = "4"
        for i in range(5):
            m.plug("usb-hub", "deep%d" % i, port=path)
            check("hubs: %d behind each other" % (i + 1), m.said("port %s: hub, 8 ports" % path.replace("4", top, 1)), m)
            path += ".1"
        if m.stick(1, path):                         # QEMU may not go so deep
            check("hubs: a stick behind five", m.said("mounted usb1p1 at /mnt/usb1p1"), m)
        m.pull("deep0")
        check("hubs: all pulled out at once", m.said("port %s: 409:55aa was pulled out" % top) and
              "hub" not in m.ask("usb"), m)
        m.type("shutdown\r")
        check("hubs: the machine switches off", m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_desktop(folder, args):
    m = UsbMachine(folder, args)
    try:
        if not m.booted("desktop") or not check("desktop: guest can log in", m.log_in("guest"), m):
            return
        for path in ("/mnt/vda1", "/mnt/vdb", "/mnt/sda1", "/mnt/nvme0"):
            m.ask("umount " + path)                  # so that all places are in sight
        m.launch("files")
        at = m.window("guest", 8) or m.window("Home", 1)
        if not check("desktop: Files opens", at is not None, m):
            return
        time.sleep(1)

        def places():                                # the list of places, at the left
            return m.screen_part(at[0] + 8, at[1] + 90, 140, at[3] - 100)

        def wait_places(wanted):
            for _ in range(12):
                if (places() == without) == wanted:
                    return True
                time.sleep(0.5)
            return False
        without = places()
        m.stick(1, "4")
        m.said("mounted usb1p1")
        check("desktop: Files shows a stick that is plugged in", wait_places(False), m)
        m.pull("st")
        m.said("was pulled out")
        check("desktop: and no longer when it is pulled out", wait_places(True), m)
    finally:
        m.stop()


def main():
    folder, args = sys.argv[1], sys.argv[2:]
    seed = int(os.environ.get("SEED", time.time()))
    random.seed(seed)
    print("usbtest: SEED=%d" % seed)
    only = os.environ.get("ONLY", "").split()
    fresh = {name: open(os.path.join(folder, name), "rb").read() for name in STICKS}
    for test in (test_stick, test_input, test_hubs, test_desktop):
        if only and test.__name__[5:] not in only:
            continue
        for name, data in fresh.items():             # each starts with new sticks
            with open(os.path.join(folder, name), "wb") as f:
                f.write(data)
        test(folder, args)
    passed = sum(results)
    print("usbtest: %d passed, %d failed" % (passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
