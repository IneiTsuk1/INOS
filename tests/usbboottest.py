#!/usr/bin/env python3
"""usb.img, started as a PC starts a USB stick (make usbboottest).

  bios     a BIOS, a processor like a small laptop's, and no serial port: what inos
           did is only in the report that it leaves on the stick
  uefi     64-bit UEFI firmware, and the PS/2 keyboard after it
  uefi32   32-bit UEFI firmware, as some small PCs have
  old      the stick on an EHCI controller, which inos has no driver for: it runs from memory
  memory   the menu's second entry: the same when asked for, and the stick stays as it was
  bare     no interval timer, HPET, PS/2 controller or serial port
  late     the stick is only there once inos waits for it
  keys     a PS/2 mouse, as most touchpads are, while keys are pressed as inos starts
  errors   transfers that fail, on the stick that inos runs from

    tests/usbboottest.py DIRECTORY

ONLY="bios uefi" in the environment runs only those. They run side by side. Needs OVMF
(packages ovmf and ovmf-ia32), mtools and e2fsprogs."""
import concurrent.futures, os, re, shutil, subprocess, sys, time

import hwtest
from hwtest import Machine
from storagetest import tool

FOLDER = os.path.join(sys.argv[1], "usbboot")
IMAGE = os.environ.get("USB_IMAGE", "usb.img")
MIB = 1 << 20
FAT, ROOT = "@@1M", 129 * MIB                   # where the partitions start
START = 240                                     # seconds, for a start with others beside it
# As a Celeron N2840 (2014): no XSAVE or AVX, no SMAP, no 1 GiB pages.
SMALL_CPU = "qemu64,+ssse3,+sse4.1,+sse4.2,+popcnt,+rdrand,+smep,+tsc-deadline,-svm"
PC = ["-cpu", SMALL_CPU, "-smp", "2", "-m", "1G", "-nic", "none", "-no-reboot", "-boot", "menu=off"]


def firmware(name, bits):
    code = "/usr/share/OVMF/OVMF%s_CODE_4M.fd" % bits
    settings = os.path.join(FOLDER, name + ".vars")
    shutil.copy("/usr/share/OVMF/OVMF%s_VARS_4M.fd" % bits, settings)
    return ["-drive", "if=pflash,format=raw,unit=0,readonly=on,file=" + code,
            "-drive", "if=pflash,format=raw,unit=1,file=" + settings]


def stick(name, controller="qemu-xhci"):
    """A new copy of the image, and QEMU's arguments for it."""
    path = os.path.join(FOLDER, name + ".img")
    subprocess.run(["cp", "--sparse=always", IMAGE, path], check=True)
    return path, ["-device", controller + ",id=usb", "-drive", "id=stick,format=raw,if=none,file=" + path,
                  "-device", "usb-storage,bus=usb.0,drive=stick,bootindex=0,removable=on"]


def report_of(path):
    """What inos says about the PC, as Windows would read it from the stick."""
    r = subprocess.run(["mtype", "-i", path + FAT, "::/inos-report.txt"], stdout=subprocess.PIPE,
                       stderr=subprocess.DEVNULL, env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
    return r.stdout.decode(errors="replace")


def check_root(path):
    """Is the root file system on the stick whole? "" or what is wrong."""
    r = subprocess.run([tool("e2fsck"), "-fn", "%s?offset=%d" % (path, ROOT)], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT)
    return "" if r.returncode == 0 else r.stdout.decode(errors="replace")


class Case:
    """One start. Collects what is wrong."""
    def __init__(self, name):
        self.name, self.problems, self.seen = name, [], []

    def check(self, what, ok):
        self.seen.append((what, bool(ok)))

    def start(self, args, machine="q35"):
        self.m = Machine(["-M", machine] + PC + args)
        return self.m

    def silent(self, path, machine, args):
        """A PC without a serial port: wait for the report's second edition."""
        args = PC + args + ["-serial", "none", "-monitor", "none", "-display", "none"]
        qemu = subprocess.Popen(["qemu-system-x86_64", "-M", machine] + args, stdin=subprocess.DEVNULL)
        text, end = "", time.time() + START
        while time.time() < end and qemu.poll() is None and "Login screen started" not in text:
            time.sleep(2)
            text = report_of(path)
        qemu.kill()
        qemu.wait()
        with open(os.path.join(FOLDER, self.name + ".report"), "w") as f:
            f.write(text)
        self.check("the report on the stick says that the login screen started", "Login screen started" in text)
        return text

    def boot(self, expect="Login screen started"):
        ok = self.m.read_until(expect, START)
        self.check("inos starts: " + expect, ok)
        return ok


def bios(c):
    path, args = stick("bios")
    text = c.silent(path, "q35", args)
    c.check("/ is the stick's second partition", "mounted usb0p2 at /\n" in text)
    c.check("the copy in memory is given back", "memory given back" in text)
    c.check("the report has the PCI devices, with the USB controller's registers",
            re.search(r"1b36:000d .*USB controller.*\n(    .*\n)+    f0:", text))
    c.check("no serial port was found, and that is no problem", "Serial COM1: none" in text)


def uefi_start(c, bits):
    path, args = stick(c.name)
    m = c.start(args + firmware(c.name, bits))
    if not c.boot():
        return
    c.check("/ is the stick's second partition", b"mounted usb0p2 at /\r\n" in m.out)
    c.check("the PS/2 keyboard works after UEFI: guest logs in", m.log_in("guest"))
    c.check("a new file is kept", m.command("save /root/kept.txt still here", "is now 11 bytes"))
    m.command("sync", "root:")
    m.type("shutdown\r")
    c.check("the PC switches off", m.wait_exit(60) is not None)
    c.check("the file is on the stick", "still here" in subprocess.run(
        [tool("debugfs"), "-R", "cat /root/kept.txt", "%s?offset=%d" % (path, ROOT)],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout.decode())
    c.check("the stick's file system is whole", not check_root(path))


def uefi(c):
    uefi_start(c, "")


def uefi32(c):
    uefi_start(c, "32")


def old(c):
    path, args = stick("old", "usb-ehci")
    m = c.start(args)
    if not c.boot():
        return
    c.check("it says that there is only an older controller", b"older USB controller (EHCI)" in m.out)
    c.check("it says that it runs from memory", b"starting from the copy in memory" in m.out)
    c.check("/ is the copy", b"mounted ram0 at /\r\n" in m.out)
    c.check("which can be changed", m.command("save /root/new.txt hello", "is now 6 bytes"))
    c.check("the report can be read at the shell", m.command("report", "---- Messages ----"))


def memory(c):
    path, args = stick("memory")
    with open(path, "rb") as f:
        f.seek(ROOT)
        before = f.read()
    conf = os.path.join(FOLDER, "memory.conf")      # as if somebody had chosen the second entry
    with open("usb/limine.conf") as f, open(conf, "w") as to:
        to.write("default_entry: 2\n" + f.read())
    subprocess.run(["mcopy", "-o", "-i", path + FAT, conf, "::/boot/limine/limine.conf"], check=True,
                   env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
    m = c.start(args)
    if not c.boot():
        return
    c.check("/ is the copy in memory", b"mounted ram0 at /\r\n" in m.out)
    c.check("the report is on the stick", "root=ram0" in report_of(path))
    m.command("save /root/new.txt hello", "is now 6 bytes")
    m.command("sync", "root:")
    m.proc.kill()
    m.proc.wait()
    with open(path, "rb") as f:
        f.seek(ROOT)
        c.check("nothing changed in the stick's root file system", f.read() == before)


def bare(c):
    path, args = stick("bare")
    text = c.silent(path, "q35,pit=off,i8042=off,hpet=off", args + ["-device", "usb-kbd,bus=usb.0"])
    c.check("the clock goes on without the interval timer", "the PIT does not tick" in text)
    c.check("the USB keyboard was found", re.search(r"keyboard", text.split("---- USB ----")[-1].split("----")[0]))


def late(c):
    path, args = stick("late")
    device = args[-1].split(",bootindex")[0]
    m = c.start(args[:-2] + ["-cdrom", "myos.iso"])
    c.check("inos waits for the disk", m.read_until("waiting for the disk to start from", START))
    driver, *rest = device.split(",")
    m.qmp_command("device_add", dict([("driver", driver), ("id", "late")] + [r.split("=") for r in rest]))
    if c.boot():
        c.check("/ is the stick that came late", b"mounted usb0p2 at /\r\n" in m.out)


def keys(c):
    path, args = stick("keys")
    m = c.start(args, "q35,vmport=off")             # no absolute pointer
    c.check("the kernel starts", m.read_until("Hello from my kernel", START))
    # Keys that nobody takes yet: their bytes lie in the controller when the mouse is asked.
    while b"Mouse ready." not in m.out and b"No PS/2 mouse" not in m.out and b"Login screen" not in m.out:
        m.key("shift")
        m.read_until("Mouse ready.", 0.05)
    c.check("the mouse is found all the same", b"Mouse ready." in m.out)
    if not c.boot():
        return
    for _ in range(5):
        m.qmp_command("input-send-event", {"events": [{"type": "rel", "data": {"axis": "x", "value": 20}}]})
        time.sleep(0.05)
    start = len(m.out)
    m.command("irqs", "mouse")
    moved = re.search(rb"IRQ 12 .* ([0-9]+) times", m.out[start:])
    c.check("its movements arrive", moved and int(moved[1]) >= 15)
    start = len(m.out)
    m.command("report", "---- Messages ----")
    c.check("the report comes to its end", m.command("echo the end", "\nthe end"))
    c.check("the report has what was said to it", b"ready, with a wheel" in m.out[start:] and b">ff <fa <aa <00" in m.out[start:])
    c.check("and the devices that the firmware names", re.search(rb"firmware names.*\r\n.*PNP0", m.out[start:]))
    c.check("the PS/2 keyboard works too: guest logs in", m.log_in("guest"))


def errors(c):
    path, args = stick("errors")
    m = c.start(args)
    if not c.boot():
        return
    for n in range(4):
        m.command("disk fail usb0 2", "will fail")
        c.check("a file written while transfers fail, %d" % (n + 1),
                m.command("save /root/e%d.txt number %d" % (n, n), "is now 9 bytes"))
        m.command("sync", "root:")
    c.check("and read again", m.command("cat /root/e3.txt", "number 3"))
    m.command("disk", "usb0p2")
    c.check("transfers did fail, and were tried again", re.search(rb"usb0 .*retries [1-9]", m.out))
    m.type("shutdown\r")
    c.check("the PC switches off", m.wait_exit(60) is not None)
    c.check("the stick's file system is whole", not check_root(path))


CASES = [bios, uefi, uefi32, old, memory, bare, late, keys, errors]


def run(case):
    c = Case(case.__name__)
    c.m = None
    try:
        case(c)
    except Exception as e:
        c.check("the test itself: %r" % e, False)
    finally:
        if c.m:
            if c.m.proc.poll() is None:
                c.m.proc.kill()
            with open(os.path.join(FOLDER, c.name + ".log"), "wb") as f:
                f.write(c.m.out)
        image = os.path.join(FOLDER, c.name + ".img")
        if all(ok for _, ok in c.seen) and os.path.exists(image):
            os.remove(image)
    return c


def main():
    shutil.rmtree(FOLDER, ignore_errors=True)
    os.makedirs(FOLDER)
    only = os.environ.get("ONLY", "").split()
    failed = 0
    # Two processors each, which are busy only while they start.
    with concurrent.futures.ThreadPoolExecutor(max(1, (os.cpu_count() or 2) - 1)) as pool:
        for c in pool.map(run, [case for case in CASES if not only or case.__name__ in only]):
            print(c.name)
            for what, ok in c.seen:
                print("  %s %s" % ("ok    " if ok else "FAILED", what), flush=True)
                failed += not ok
    print("usbboottest: %s" % ("%d FAILED (logs in %s)" % (failed, FOLDER) if failed else "all passed"))
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
