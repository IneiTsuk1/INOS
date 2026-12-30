#!/usr/bin/env python3
"""inos on a computer that has other systems' disks (make disktest).

  beside   a disk as a PC has it, with an EFI partition, ext4, an ext3 that was not
           cleanly unmounted, and NTFS, and exFAT on another: inos reads all of
           them, and does not change a byte of them; also not when somebody tries
  alone    without a disk of its own, inos starts from none of them, and says so
  asked    root=NAME on the kernel's command line, and mount -w: then it writes, and
           only there
  crypt    encrypted disks: cryptsetup made one, inos makes one; opened, closed,
           pulled out while open
  window   the same from the Disks app

    tests/disktest.py DIRECTORY QEMU-ARGUMENTS...

ONLY="beside crypt" in the environment runs only those parts. Python's standard
library only; and mke2fs, debugfs, mkfs.fat, mcopy, mkntfs, ntfscp, mkfs.exfat,
fsck.exfat and cryptsetup."""
import hashlib, os, re, shutil, subprocess, sys, time, zlib

import hwtest
from hwtest import BOOT_TIMEOUT, Machine, results
from storagetest import check, tool

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
import make_disk

hwtest.SUITE = "disktest"
HERE = os.path.dirname(os.path.abspath(__file__))
MIB = 1 << 20
SECRET = "open sesame 1"
OLD, NEW = b"this is what was there before\n", b"this is only in the journal\n"


def run(*command, **more):
    r = subprocess.run([tool(command[0])] + [str(c) for c in command[1:]], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, **more)
    if r.returncode != 0:
        sys.exit("disktest: %s: %s" % (command[0], r.stdout.decode(errors="replace")))
    return r.stdout.decode(errors="replace")


def blank(path, mib):
    with open(path, "wb") as f:
        f.truncate(mib * MIB)
    return path


def digest(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


class Disks:
    """The images, in one folder."""
    # The partitions of the PC's disk: name, type, MiB.
    PARTS = (("efi", 0xEF, 40), ("ext4", 0x83, 40), ("ext3", 0x83, 24), ("ntfs", 0x07, 24))

    def __init__(self, folder):
        self.folder = os.path.join(folder, "others")
        shutil.rmtree(self.folder, ignore_errors=True)
        os.makedirs(self.folder)
        files = self.path("files")
        os.mkdir(files)
        with open(os.path.join(files, "hello.txt"), "wb") as f:
            f.write(OLD.ljust(4096, b"."))
        with open(os.path.join(files, "big.bin"), "wb") as f:
            f.write(os.urandom(3 * MIB))
        made = {name: blank(self.path(name), mib) for name, _, mib in self.PARTS}
        run("mkfs.fat", "-F", 32, "-s", 1, "-n", "SYSTEM", made["efi"])
        run("mcopy", "-i", made["efi"], os.path.join(files, "hello.txt"), "::/")
        run("mke2fs", "-q", "-t", "ext4", "-b", 4096, "-L", "ubuntu", "-d", files, made["ext4"])
        run("mke2fs", "-q", "-t", "ext3", "-b", 4096, "-J", "size=4", "-L", "debian", "-d", files, made["ext3"])
        run("mkntfs", "-q", "-F", "-L", "Windows", made["ntfs"])
        run("ntfscp", "-f", made["ntfs"], os.path.join(files, "hello.txt"), "hello.txt")
        run("ntfscp", "-f", made["ntfs"], os.path.join(files, "big.bin"), "big.bin")
        # As after a power cut: a change that is in the journal alone.
        block = run("debugfs", "-R", "blocks /hello.txt", made["ext3"]).split("\n")[-2].strip()
        with open(self.path("new"), "wb") as f:
            f.write(NEW.ljust(4096, b"."))
        run("debugfs", "-w", "-f", "/dev/stdin", made["ext3"],
            input=("jo\njw -b %s %s\njc\n" % (block, self.path("new"))).encode())
        start, entries = 1, []
        self.starts = {}
        for name, kind, mib in self.PARTS:
            entries.append((kind, start * 2048, mib * 2048))
            self.starts[name] = start
            start += mib
        self.pc = blank(self.path("pc.img"), start + 1)
        with open(self.pc, "r+b") as f:
            f.write(make_disk.mbr((start + 1) * 2048, entries))
            for name, _, mib in self.PARTS:
                f.seek(self.starts[name] * MIB)
                with open(made[name], "rb") as part:
                    f.write(part.read())
        self.card = blank(self.path("card.img"), 16)
        run("mkfs.exfat", "-L", "CAMERA", self.card)

    def path(self, name):
        return os.path.join(self.folder, name)

    def part(self, name):
        """What is in a partition of the PC's disk now, as a file of its own."""
        mib = {n: m for n, _, m in self.PARTS}[name]
        out = self.path(name + ".now")
        with open(self.pc, "rb") as f, open(out, "wb") as to:
            f.seek(self.starts[name] * MIB)
            to.write(f.read(mib * MIB))
        return out


class DiskMachine(Machine):
    def __init__(self, args, iso, root, *disks):
        args = args + ["-cdrom", iso]
        if root:
            args += ["-drive", "id=root,file=%s,format=raw,if=none" % root, "-device", "ide-hd,drive=root,bus=piix.0,unit=0"]
        for i, disk in enumerate(disks):                # vda, vdb ...
            args += ["-drive", "id=d%d,file=%s,format=raw,if=none" % (i, disk), "-device", "virtio-blk-pci,drive=d%d" % i]
        super().__init__(args)

    def ask(self, line, *answers):
        """What a command prints; it is typed the answers when it asks for something."""
        self.type("\r")
        self.read_until("\0never\0", 0.3)
        start = len(self.out)
        self.type(line + "; echo the end\r")
        for question, answer in answers:
            self.read_until(question, 30, start)
            time.sleep(0.2)
            start_of_answer = len(self.out)
            self.type(answer + "\r")
            self.read_until("\n", 5, start_of_answer)
        self.read_until("\nthe end", 60, start)
        text = self.out[start:].decode(errors="replace")
        return text[text.rfind("\x1b[K"):]

    def booted(self, what):
        return check("%s: boots to the shell" % what, self.read_until("Type help and press Enter.", BOOT_TIMEOUT), self)

    def off(self):
        """Sync and power down, as somebody would who is done."""
        self.type("shutdown\r")
        self.wait_exit(30)
        self.stop()


def own_root(folder):
    root = os.path.join(folder, "disktest-root.img")
    shutil.copyfile("testroot.img", root)
    return root


def test_beside(folder, args, disks):
    before = digest(disks.pc), digest(disks.card)
    m = DiskMachine(args, "myos.iso", own_root(folder), disks.pc, disks.card)
    try:
        if not m.booted("beside"):
            return
        said = m.out.decode(errors="replace")
        check("beside: it starts from its own disk", "mounted ata0 at /\n" in said.replace("\r", ""), m)
        for name in ("vda1", "vda2", "vda3", "vda4", "vdb"):
            check("beside: %s can only be read" % name,
                  "mounted %s at /mnt/%s, read-only: it is not marked as inos's" % (name, name) in said, m)
        check("beside: it knows what they are", all(w in m.ask("cat /proc/volumes") for w in (
            "holds vda1 fat32 other", "holds vda2 ext4 other", "holds vda3 ext3 other", "holds vda4 ntfs other",
            "holds vdb exfat other", "holds ata0 ext3 inos")), m)
        for name in ("vda1", "vda2", "vda4"):
            check("beside: a file on %s" % name, OLD.decode().strip() in m.ask("cat /mnt/%s/hello.txt" % name), m)
        check("beside: a file as the journal of vda3 has it", NEW.decode().strip() in m.ask("cat /mnt/vda3/hello.txt"), m)
        with open(disks.path("files/big.bin"), "rb") as f:
            want = "sum %08x" % zlib.adler32(f.read())
        for name in ("vda2", "vda3", "vda4"):
            check("beside: a big file on %s" % name, want in m.ask("run lua /tests/sum.lua /mnt/%s/big.bin" % name), m)
        for name in ("vda1", "vda2", "vda3", "vda4", "vdb"):
            m.ask("save /mnt/%s/new.txt no" % name)
            check("beside: a program cannot write to %s" % name,
                  "Read-only file system" in m.ask("run cp /etc/passwd /mnt/%s/new.txt" % name), m)
            m.ask("run rm /mnt/%s/hello.txt" % name)
            m.ask("run mkdir /mnt/%s/directory" % name)
        check("beside: not even with mount -w what it can only read",
              "can only read" in m.ask("umount /mnt/vda2; run mount -w vda2 /mnt/vda2"), m)
        check("beside: but it can be mounted again", OLD.decode().strip() in m.ask("mount vda2 /mnt/vda2; cat /mnt/vda2/hello.txt"), m)
        m.ask("sync")
        m.off()
        check("beside: not a byte of the PC's disk has changed", digest(disks.pc) == before[0])
        check("beside: nor of the card", digest(disks.card) == before[1])
    finally:
        m.stop()


def test_alone(folder, args, disks):
    before = digest(disks.pc), digest(disks.card)
    m = DiskMachine(args, "myos.iso", None, disks.pc, disks.card)
    try:
        check("alone: it says that no disk is its own", m.read_until("no disk is marked as inos's", BOOT_TIMEOUT), m)
        check("alone: and still shows what is there", m.read_until("mounted vda3 at /mnt/vda3, read-only", 20), m)
        m.read_until("\0never\0", 8)
        check("alone: it starts from none of them", b"at /\r" not in m.out and b"at /\n" not in m.out, m)
    finally:
        m.stop()
    check("alone: not a byte has changed", (digest(disks.pc), digest(disks.card)) == before)


def test_asked(folder, args, disks):
    # Its own disk, but without the mark: another ext3 disk to it, unless root= names it.
    root = own_root(folder)
    run("tune2fs", "-L", "other", root)
    others = {name: digest(disks.part(name)) for name in ("efi", "ext4", "ntfs")}
    m = DiskMachine(args, "build/root-name.iso", None, disks.pc, root, disks.card)
    try:
        if not m.booted("asked"):
            return
        check("asked: root=vdb starts from the disk of that name", b"mounted vdb at /" in m.out, m)
        said = m.ask("umount /mnt/vda3; run mount -w vda3 /mnt/linux")
        check("asked: mount -w", "mount:" not in said, m)
        check("asked: it can be written", "it stays" in m.ask("save /mnt/linux/kept.txt it stays; cat /mnt/linux/kept.txt"), m)
        m.ask("umount /mnt/vdc; run mount -w vdc /mnt/card; run mkdir /mnt/card/DCIM")
        m.ask("run cp /mnt/vda2/big.bin /mnt/card/DCIM/a-longer-name.bin")
        with open(disks.path("files/big.bin"), "rb") as f:
            want = "sum %08x" % zlib.adler32(f.read())
        check("asked: exFAT too", want in m.ask("run lua /tests/sum.lua /mnt/card/DCIM/a-longer-name.bin"), m)
        check("asked: umount ends it", "Read-only" in m.ask(
            "umount /mnt/linux; mount vda3 /mnt/linux; run cp /etc/passwd /mnt/linux/no.txt"), m)
        m.off()
    finally:
        m.stop()
    check("asked: the other partitions are as they were",
          {name: digest(disks.part(name)) for name in others} == others)
    ext3 = disks.part("ext3")
    code = subprocess.run([tool("e2fsck"), "-f", "-n", ext3], capture_output=True, text=True)
    check("asked: e2fsck finds nothing wrong", code.returncode == 0) or print(code.stdout)
    check("asked: the file is there", "it stays" in run("debugfs", "-R", "cat /kept.txt", ext3))
    check("asked: and the journal's change", NEW.decode().strip() in run("debugfs", "-R", "cat /hello.txt", ext3))
    code = subprocess.run([tool("fsck.exfat"), "-n", disks.card], capture_output=True, text=True)
    check("asked: fsck.exfat finds nothing wrong", code.returncode == 0 and "clean" in code.stdout) or print(code.stdout)


def test_crypt(folder, args, disks):
    theirs, ours = blank(disks.path("theirs.img"), 60), blank(disks.path("ours.img"), 40)
    secret = disks.path("secret")
    with open(secret, "w") as f:
        f.write(SECRET)
    # An ext3 file system, encrypted where it is by cryptsetup.
    run("mke2fs", "-q", "-F", "-t", "ext3", "-b", 4096, "-L", "theirs", "-d", disks.path("files"), theirs, "50M")
    run("cryptsetup", "reencrypt", "--encrypt", "-q", "--type", "luks2", "--reduce-device-size", "8M", "--key-file", secret,
        "--disable-locks",                              # they are in a folder of root's; nobody else has this disk
        "--pbkdf", "argon2id", "--pbkdf-memory", 32768, "--pbkdf-parallel", 2, "--pbkdf-force-iterations", 4, theirs)
    before = digest(theirs)
    args = args + ["-blockdev", "driver=raw,node-name=stick,file.driver=file,file.filename=" + theirs]
    m = DiskMachine(args, "myos.iso", own_root(folder), ours)
    try:
        if not m.booted("crypt"):
            return
        m.qmp_command("device_add", {"driver": "usb-storage", "id": "st", "bus": "xhci.0", "drive": "stick"})
        m.read_until("usb0", 20)
        time.sleep(1)
        check("crypt: it knows an encrypted disk", "holds usb0 luks other" in m.ask("cat /proc/volumes"), m)
        check("crypt: a wrong passphrase", "not its passphrase" in m.ask("run cryptdisk open usb0", ("Passphrase:", "guess")), m)
        said = m.ask("run cryptdisk open usb0", ("Passphrase:", SECRET))
        check("crypt: the right one opens it, to be read", "usb0 is open as crypt0, mounted at /mnt/crypt0, to be read" in said, m)
        check("crypt: the passphrase does not show", SECRET not in said, m)
        check("crypt: a file on it", OLD.decode().strip() in m.ask("cat /mnt/crypt0/hello.txt"), m)
        with open(disks.path("files/big.bin"), "rb") as f:
            want = "sum %08x" % zlib.adler32(f.read())
        check("crypt: a big file on it", want in m.ask("run lua /tests/sum.lua /mnt/crypt0/big.bin"), m)
        check("crypt: it is open once", "in use" in m.ask("run cryptdisk open usb0"), m)

        said = m.ask("run cryptdisk format vda", ("go on:", "vda"), ("New passphrase:", SECRET), ("Again:", SECRET))
        check("crypt: a new one", "vda is open as crypt1, mounted at /mnt/crypt1\n" in said.replace("\r", ""), m)
        check("crypt: it can be written", want in m.ask(
            "run cp /mnt/crypt0/big.bin /mnt/crypt1/big.bin; save /mnt/crypt1/note.txt a secret; run lua /tests/sum.lua /mnt/crypt1/big.bin"), m)
        check("crypt: nobody writes under it", "in use" in m.ask("run mkfs -y vda"), m)
        check("crypt: it closes", "crypt1" not in m.ask("run cryptdisk close crypt1; cat /proc/volumes"), m)
        check("crypt: and opens again", "a secret" in m.ask("run cryptdisk open vda; cat /mnt/crypt1/note.txt", ("Passphrase:", SECRET)), m)
        check("crypt: with all of it", want in m.ask("run lua /tests/sum.lua /mnt/crypt1/big.bin"), m)

        m.type("run sh /tests/usb.sh hold /mnt/crypt0/hello.txt\r")
        time.sleep(1)
        m.qmp_command("device_del", {"id": "st"})
        check("crypt: pulled out while it is open", m.read_until("was pulled out", 20), m)
        check("crypt: the program with a file on it goes on, and gets an error", m.read_until("usb: an open file fails", 20), m)
        said = m.ask("cat /proc/volumes")
        check("crypt: both are gone", "crypt0" not in said and "usb0" not in said and "crypt1" in said, m)
        m.off()
    finally:
        m.stop()
    check("crypt: the disk that was only read has not changed", digest(theirs) == before)
    with open(ours, "rb") as f:
        data = f.read()
    check("crypt: nothing on ours can be read without the key", b"a secret" not in data and b"note.txt" not in data and b"lost+found" not in data)
    code = subprocess.run([tool("cryptsetup"), "open", "--test-passphrase", "--key-file", secret, ours])
    check("crypt: cryptsetup opens ours", code.returncode == 0)
    luks = os.path.join(HERE, "..", "build", "unit", "lukstool")
    run(luks, ours, "decrypt", SECRET)
    with open(ours, "r+b") as f:
        f.truncate(39 * MIB)                            # what is inside starts after 1 MiB
    code = subprocess.run([tool("e2fsck"), "-f", "-n", ours], capture_output=True, text=True)
    check("crypt: e2fsck finds nothing wrong in it", code.returncode == 0) or print(code.stdout)
    check("crypt: the file is there", "a secret" in run("debugfs", "-R", "cat /note.txt", ours))


def test_window(folder, args, disks):
    """The Disks app: guest allows changes on a disk, and unlocks an encrypted one."""
    luks = blank(disks.path("window.img"), 24)
    secret = disks.path("secret")
    with open(secret, "w") as f:
        f.write(SECRET)
    run(os.path.join(HERE, "..", "build", "unit", "lukstool"), luks, "format", SECRET, 32768)
    m = DiskMachine(args + ["-device", "usb-kbd,bus=xhci.0", "-device", "usb-tablet,bus=xhci.0"], "myos.iso", own_root(folder), disks.pc, luks)

    def click(x, y):
        m.pointer(x, y, (1280, 800))
        for down in (True, False):
            m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": "left"}}]})
            time.sleep(0.05)
        time.sleep(0.4)

    def wait(text):
        for _ in range(20):
            if text in m.ask("cat /proc/volumes"):
                return True
            time.sleep(0.5)
        return False

    try:
        if not m.booted("window") or not check("window: guest logs in", m.log_in("guest"), m):
            return
        m.launch("disks")
        at = m.window("Disks", 8)
        if not check("window: Disks opens", at is not None, m):
            return
        time.sleep(0.5)
        x, y = at[0] + 3, at[1] + hwtest.TITLE
        change, allow = (x + 580 - 12 - 45, y + 480 - 12 - 15), (x + 580 - 12 - 252, y + 480 - 12 - 15)
        names = re.findall(r"^disk (\S+) ", m.ask("cat /proc/volumes").replace("\r", ""), re.M)

        def choose(name):
            click(x + 100, y + 12 + 4 + 13)
            for _ in range(names.index(name)):
                m.key("down")
            time.sleep(0.4)
        choose("ata0")
        click(*allow)
        check("window: its own disk needs no leave", m.window("Allow changes", 1) is None, m)
        choose("vda1")
        click(*allow)
        check("window: Allow changes asks first", m.window("Allow changes") is not None, m)
        m.key("tab")
        m.key("ret")                                    # (Enter alone is Cancel)
        m.window("Only root may do this", 8)
        m.keys("root\n")
        time.sleep(3)
        check("window: then the disk can be changed", "allowed" in m.ask("save /mnt/vda1/new.txt allowed; cat /mnt/vda1/new.txt"), m)
        choose("vdb")
        click(*change)
        check("window: Unlock asks for the passphrase", m.window("Unlock", 8) is not None, m)
        m.keys(SECRET + "\n")
        m.window("Only root may do this", 8)
        m.keys("root\n")
        check("window: the encrypted disk opens", wait("opened crypt0 vdb") and wait("mount crypt0 ext2"), m)
        names.append("crypt0")
        choose("crypt0")
        click(*change)
        m.window("Only root may do this", 8)
        m.keys("root\n")
        time.sleep(3)
        check("window: Lock closes it", "crypt0" not in m.ask("cat /proc/volumes"), m)
    finally:
        m.stop()


def main():
    folder, args = sys.argv[1], sys.argv[2:]
    only = os.environ.get("ONLY", "").split()
    disks = Disks(folder)
    for name, test in (("beside", test_beside), ("alone", test_alone), ("asked", test_asked), ("crypt", test_crypt),
                       ("window", test_window)):
        if not only or name in only:
            test(folder, args, disks)
    passed = sum(1 for r in results if r)
    print("disktest: %d passed, %d failed" % (passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
