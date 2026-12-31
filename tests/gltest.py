#!/usr/bin/env python3
"""The graphics card with 3D, virtio-vga-gl (make gltest; docs/graphics.md).

QEMU shows such a card's picture only in a window of its own, with OpenGL. So each start
has an X server without a monitor (Xvfb), which keeps its screen in a file: that is where
the pictures here come from. The host's processor does the drawing.

  rounds   the text console and the desktop take turns, and the machine sleeps
  kill     the display server is killed
  cut      the card is cut off
  panic    the kernel panics, while another CPU has interrupts off

    tests/gltest.py DIRECTORY QEMU-ARGUMENTS...

ONLY="rounds cut" in the environment runs only those. They run side by side. Needs the
packages xvfb, qemu-system-gui, qemu-system-modules-opengl and libgl1-mesa-dri."""
import collections, concurrent.futures, os, re, shutil, struct, subprocess, sys, time

from hwtest import BOOT_TIMEOUT, Machine

FOLDER = os.path.join(sys.argv[1], "gl")
ARGS = sys.argv[2:]
CARD = ["-vga", "none", "-device", "virtio-vga-gl"]
CONSOLE = (30, 58, 138)                         # what is behind the text,
PANIC = (16, 24, 39)                            # and a panic's


class Case:
    def __init__(self, name, number):
        self.name, self.seen = name, []
        self.folder = os.path.join(FOLDER, name)
        os.makedirs(self.folder)
        display = ":%d" % (90 + number)
        self.x = subprocess.Popen(["Xvfb", display, "-screen", "0", "1400x900x24", "-fbdir", self.folder, "-nolisten", "tcp"],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1)
        self.m = Machine(ARGS + CARD, display="gtk,gl=on",
                         env=dict(os.environ, DISPLAY=display, LIBGL_ALWAYS_SOFTWARE="1", GDK_BACKEND="x11"))

    def check(self, what, ok):
        self.seen.append((what, bool(ok)))

    def shows(self):
        """"console", "panic", "picture" or "nothing": what most of QEMU's window is."""
        with open(os.path.join(self.folder, "Xvfb_screen0"), "rb") as f:
            data = f.read()                     # an XWD file: a header of big-endian numbers
        header = struct.unpack(">25I", data[:100])
        size, step, colours = header[0], header[12], header[19]
        at = size + colours * 12
        # Below QEMU's menu, in the smallest window that it opens.
        seen = collections.Counter()
        for y in range(60, 480, 4):
            for x in range(10, 620, 4):
                p = at + y * step + x * 4
                seen[(data[p + 2], data[p + 1], data[p])] += 1
        colour, most = seen.most_common(1)[0]
        if most > sum(seen.values()) / 2:
            return {CONSOLE: "console", PANIC: "panic"}.get(colour, "nothing")
        return "picture" if len(seen) > 100 else "nothing"

    def comes(self, what, seconds=20):
        end = time.time() + seconds
        while time.time() < end and self.alive():
            if self.shows() == what:
                return True
            time.sleep(0.5)
        return False

    def alive(self):
        return self.m.proc.poll() is None

    def run(self):
        m = self.m
        try:
            self.check("starts, with the card", m.read_until("Type help and press Enter.", BOOT_TIMEOUT) and
                       b"virtio-gpu: a graphics card with 3D" in m.out)
            self.check("root can log in, and the desktop shows", m.log_in("root") and self.comes("picture"))
            getattr(self, self.name)()
            self.check("QEMU still runs, and its OpenGL too", self.alive() and b"eglMakeCurrent" not in m.out)
        except Exception as e:
            self.check("the test itself: %r" % e, False)
        finally:
            m.stop()
            self.x.kill()
            self.x.wait()
        with open(os.path.join(FOLDER, self.name + ".log"), "wb") as f:
            f.write(m.out)
        return self

    # ---- The cases ----

    def rounds(self):
        m = self.m
        for i in range(3):
            m.command("service stop session", "root:")
            self.check("the text console gets the screen back (%d)" % (i + 1), self.comes("console"))
            m.command("service start session", "root:")
            self.check("and the login screen after it (%d)" % (i + 1), self.comes("picture"))
        m.settle()
        m.type("suspend 4\r")
        self.check("the picture is off while the machine sleeps", self.comes("nothing", 6))
        self.check("and then shows again", self.comes("picture"))

    def kill(self):
        m = self.m
        m.command("desktop", "The desktop has ended.")
        m.command("start displaytest serve 60", "displaytest: serving")
        self.check("a program becomes the display server", self.comes("nothing"))      # one colour, for the most part
        started = re.findall(r"Started displaytest as thread (\d+)", m.out.decode(errors="replace"))
        m.command("kill %s" % started[-1], "ended by signal 9")
        self.check("killed, it gives the screen back", self.comes("console"))

    def cut(self):
        m = self.m
        listed = len(m.out)
        m.command("drivers", "virtio-gpu: 0 strikes")
        where = re.search(r"(\w\w:\w\w\.\w)  1af4:1050", m.out[listed:].decode(errors="replace")).group(1)
        self.check("cut the card off", m.command("drivers cut " + where, "is cut off"))
        time.sleep(1)
        self.check("inos says that its screen stays", m.command("run logs", "its screen stays as it is"))
        m.command("desktop", "The desktop has ended.")
        self.check("and goes on", m.command("desktop root", "root:") and m.command("gfx info", "Graphics card: none"))

    def panic(self):
        m = self.m
        m.settle()
        start = len(m.out)
        m.type("panic stuck\r")
        self.check("the kernel panics", m.read_until("System halted.", 30, start))
        self.check("and shows it on the screen", self.comes("panic"))


CASES = ["rounds", "kill", "cut", "panic"]


def main():
    names = os.environ.get("ONLY", "").split() or CASES
    shutil.rmtree(FOLDER, ignore_errors=True)
    os.makedirs(FOLDER)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        for case in pool.map(lambda name: Case(name, CASES.index(name)).run(), names):
            print("gltest: " + case.name)
            for what, ok in case.seen:
                print("  %s %s" % ("ok    " if ok else "FAILED", what))
                failed += not ok
            if not all(ok for _, ok in case.seen):
                print(case.m.out[-2000:].decode(errors="replace"))
    print("gltest: %s" % ("%d FAILED" % failed if failed else "all passed"))
    sys.exit(1 if failed else 0)


main()
