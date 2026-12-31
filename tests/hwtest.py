#!/usr/bin/env python3
"""Hardware tests that need the host's help (make test runs them after
the self-test): typing on the serial port, typing on the USB keyboard
and moving the USB mouse, pressing the ACPI power button, resetting
through the ACPI reset register, booting to the desktop and using its
launcher, and using the desktop with the mouse
and keys (checking what reaches the screen with QEMU's screendump).

    tests/hwtest.py QEMU-ARGUMENTS...

Each test boots QEMU with the given arguments (myos.iso, not the
self-test image), plus a serial port on our stdin/stdout and a QMP
socket for "pressing buttons", then talks to the shell over the serial
port. Python's standard library only."""
import http.client, http.server, json, os, re, select, socket, ssl, struct, subprocess, sys, tempfile, threading, time, zlib

SUITE = os.path.splitext(os.path.basename(sys.argv[0]))[0]      # hwtest, or storagetest, which uses this too
BOOT_TIMEOUT = 90
STEP_TIMEOUT = 30


# The desktop's looks: user/desktop/desktop/desktop.h, user/lib/ui/theme.c.
TITLE = 30                                           # a title bar's height
MIDNIGHT, FROST, ACCENT = (16, 24, 39), (237, 242, 250), (71, 139, 222)
BAR_LINE = (16, 22)                                  # under the bar's INOS while the launcher is open


class Machine:
    def __init__(self, args, display="none", env=None):
        self.dir = tempfile.mkdtemp(prefix="inos-hw.")
        self.qmp_path = os.path.join(self.dir, "qmp.sock")
        self.proc = subprocess.Popen(
            ["qemu-system-x86_64"] + args +
            ["-serial", "stdio", "-display", display, "-qmp", "unix:" + self.qmp_path + ",server,nowait"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.out = b""
        self.qmp = None

    def read_until(self, text, timeout=STEP_TIMEOUT, start=0):
        """Wait until `text` appears in the output after offset `start`."""
        want = text.encode()
        deadline = time.time() + timeout
        while want not in self.out[start:]:
            left = deadline - time.time()
            if left <= 0 or self.proc.poll() is not None and not self._pending():
                return False
            r, _, _ = select.select([self.proc.stdout], [], [], min(left, 0.5))
            if r:
                data = os.read(self.proc.stdout.fileno(), 65536)
                if not data:
                    return want in self.out[start:]
                self.out += data
        return True

    def _pending(self):
        r, _, _ = select.select([self.proc.stdout], [], [], 0)
        return bool(r)

    def type(self, text):
        """Type on the serial port, a little at a time, like a person."""
        for ch in text:
            self.proc.stdin.write(ch.encode())
            self.proc.stdin.flush()
            time.sleep(0.005)

    def settle(self):
        """Read until nothing has come for a moment: the end of a command's
        output, and the prompt after it. Whoever waits for the next prompt would
        take this one for it, and look at the answer before it is there."""
        end = time.time() + 0.5
        while time.time() < end and select.select([self.proc.stdout], [], [], 0.04)[0]:
            data = os.read(self.proc.stdout.fileno(), 65536)
            if not data:
                return
            self.out += data

    def command(self, line, expect, timeout=STEP_TIMEOUT):
        self.settle()
        start = len(self.out)
        self.type(line + "\r")
        found = self.read_until(expect, timeout, start)
        if found and expect == "root:":              # that may be the echo: wait for the next prompt
            self.read_until("\nroot:", 2, start)
        self.settle()
        return found

    def qmp_command(self, name, arguments=None):
        if self.qmp is None:
            s = socket.socket(socket.AF_UNIX)
            for _ in range(50):
                try:
                    s.connect(self.qmp_path)
                    break
                except OSError:
                    time.sleep(0.1)
            self.qmp = s.makefile("rw")
            self.qmp.readline()                              # the greeting
            self._qmp_send("qmp_capabilities")
        return self._qmp_send(name, arguments)

    def _qmp_send(self, name, arguments=None):
        msg = {"execute": name}
        if arguments:
            msg["arguments"] = arguments
        self.qmp.write(json.dumps(msg) + "\n")
        self.qmp.flush()
        while True:
            reply = json.loads(self.qmp.readline())
            if "return" in reply or "error" in reply:
                return reply

    def usb_type(self, text):
        """Type on the USB keyboard. QEMU sends input to the keyboard the
        guest used last, which is the USB one once its driver polls it.
        (Naming the device with "device" crashes QEMU 8.2 with -display
        none, so the test checks the USB report counts instead.)"""
        names = {" ": "spc", "\n": "ret"}
        for ch in text:
            key = {"type": "qcode", "data": names.get(ch, ch)}
            for down in (True, False):
                self.qmp_command("input-send-event", {"events": [
                    {"type": "key", "data": {"down": down, "key": key}}]})
                time.sleep(0.02)

    def key(self, name):
        """Press and let go of one key (a QEMU "qcode"), on whichever
        keyboard the guest used last."""
        for down in (True, False):
            self.qmp_command("input-send-event", {"events": [
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}]})
            time.sleep(0.03)

    def keys(self, text):
        """Type on the keyboard, whoever has the keys."""
        names = {" ": "spc", "\n": "ret", "/": "slash", "-": "minus", ".": "dot", "\t": "tab"}
        for ch in text:
            if ch == ":":
                self.combo("shift", "semicolon")
            else:
                self.key(names.get(ch, ch))

    def combo(self, *names):
        """Press these keys in turn, then let them all go."""
        for key, down in [(n, True) for n in names] + [(n, False) for n in reversed(names)]:
            self.qmp_command("input-send-event", {"events": [
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": key}}}]})
            time.sleep(0.03)

    def control(self, name):
        """Ctrl and a key."""
        self.combo("ctrl", name)

    def wheel(self, steps):
        """Turn the mouse wheel: positive is down."""
        for _ in range(abs(steps)):
            for down in (True, False):
                self.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {
                    "down": down, "button": "wheel-down" if steps > 0 else "wheel-up"}}]})
                time.sleep(0.03)

    def pointer(self, x, y, screen, buttons=None):
        """Move QEMU's absolute pointer to (x, y) on a screen of this
        size, and set the left button if `buttons` is given."""
        w, h = screen
        x, y = max(0, min(x, w - 1)), max(0, min(y, h - 1))
        events = [{"type": "abs", "data": {"axis": "x", "value": x * 32767 // (w - 1)}},
                  {"type": "abs", "data": {"axis": "y", "value": y * 32767 // (h - 1)}}]
        if buttons is not None:
            events.append({"type": "btn", "data": {"down": buttons, "button": "left"}})
        self.qmp_command("input-send-event", {"events": events})
        time.sleep(0.1)

    def screen_part(self, x, y, w, h):
        """Its rows of red, green and blue bytes, from QEMU's screendump."""
        path = os.path.join(self.dir, "screen.ppm")
        self.qmp_command("screendump", {"filename": path})
        with open(path, "rb") as f:
            data = f.read()
        fields, at = [], 0
        while len(fields) < 4:                       # P6, width, height, maximum
            while data[at:at + 1].isspace():
                at += 1
            end = at
            while not data[end:end + 1].isspace():
                end += 1
            fields.append(data[at:end])
            at = end
        at += 1
        width = int(fields[1])
        starts = [at + (row * width + x) * 3 for row in range(y, y + h)]
        return [data[i:i + 3 * w] for i in starts]

    def screen_pixel(self, x, y):
        """The colour at (x, y) on the screen."""
        return tuple(self.screen_part(x, y, 1, 1)[0])

    def window(self, title, tries=5):
        """(x, y, width, height) of a window, from the windows command
        (asked again for a few seconds while it is not there yet)."""
        for _ in range(tries):
            self.settle()
            start = len(self.out)
            self.type("windows\r")
            self.read_until("\nroot:", 10, start)
            listing = self.out[start:].decode(errors="replace")
            m = re.search(r"\d+  %s: at (-?\d+),(-?\d+), (\d+) x (\d+) pixels" % re.escape(title), listing)
            if m:
                return tuple(int(v) for v in m.groups())
            time.sleep(1)
        return None

    def number(self, title):
        """What the windows command calls it by, for a title of several words."""
        self.window(title)
        found = re.findall(r"(\d+)  %s: at " % re.escape(title), self.out.decode(errors="replace"))
        return found[-1] if found else "0"

    def panel(self, name):
        """(x, y, width, height) of the bar, the dock or another panel, or None:
        it does not show."""
        self.settle()
        start = len(self.out)
        self.type("windows panels\r")
        self.read_until("\n  menu: ", 10, start)
        self.read_until("\nroot:", 10, len(self.out) - 1)
        m = re.search(r"  %s: at (-?\d+),(-?\d+), (\d+) x (\d+) pixels" % name, self.out[start:].decode(errors="replace"))
        return tuple(int(v) for v in m.groups()) if m else None

    def dock_cell(self, i):
        """Where to click for it: 0 is the launcher, then come the 3 programs in
        /etc/dock, a line, and the other windows."""
        for _ in range(20):                          # after a login it comes a little later than the windows
            dock = self.panel("dock")
            if dock:
                break
            time.sleep(0.3)
        x, y, w, h = dock
        return x + 6 + 46 * i + (11 if i > 3 else 0) + 23, y + h // 2

    def desktop_shows(self, tries=20):
        """Is a user's desktop there, or within some seconds? Its dock says so."""
        for _ in range(tries):
            if self.panel("dock"):
                return True
            time.sleep(0.5)
        return False

    def process(self, name):
        """Its number, or None if there is none."""
        start = len(self.out)
        self.command("ps", "powerbtn")
        self.read_until("\nroot:", 5, start + 8)
        ids = re.findall(rb"\n +(\d+) [^\n]*  %s\r?(?=\n)" % name.encode(), self.out[start:])
        return ids[-1].decode() if ids else None

    def wait_process(self, name, old=None):
        """The same once it runs, as another process than `old`; None if not within 10 seconds."""
        deadline = time.time() + 10
        while time.time() < deadline:
            now = self.process(name)
            if now not in (None, old):
                return now
            time.sleep(0.3)
        return None

    def launch(self, name):
        """Open the launcher, search for this, and press Enter on it."""
        self.key("meta_l")
        for _ in range(20):                          # on a slow machine it may still be starting
            if self.panel("launcher"):
                break
            time.sleep(0.3)
        self.keys(name)
        time.sleep(0.3)
        self.key("ret")

    def log_in(self, name, password=None):
        """At the login screen: type a name and a password. True once the
        user's desktop is there."""
        if self.window("Log in") is None:
            return False
        self.keys("%s\t%s\n" % (name, password or name))
        return self.desktop_shows()

    def wait_exit(self, timeout=STEP_TIMEOUT):
        deadline = time.time() + timeout
        while self.proc.poll() is None and time.time() < deadline:
            self.read_until("\0never\0", 0.5)
        self.read_until("\0never\0", 0.2)
        return self.proc.poll()

    def stop(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()


results = []


def check(name, ok, machine=None):
    results.append(ok)
    print("%s: %s %s" % (SUITE, "ok    " if ok else "FAILED", name), flush=True)
    if not ok and machine is not None:
        print("---- last output ----")
        print(machine.out[-2000:].decode(errors="replace"))
        print("---------------------")


def test_serial_and_power_button(args):
    m = Machine(args)
    try:
        booted = m.read_until("Type help and press Enter.", BOOT_TIMEOUT)
        check("boots to the shell", booted, m)
        if not booted:
            return
        check("a command typed on the serial port runs",
              m.command("echo typed over serial", "typed over serial"), m)
        check("arrow keys over the serial port edit the line",
              m.command("echo abd\x1b[Dc", "abcd"), m)
        check("the serial port's input counts bytes", m.command("serial", "console input in use"), m)
        # The login screen has the keyboard: leave it for the text console.
        m.command("desktop", "The desktop has ended.")
        time.sleep(0.5)
        start = len(m.out)
        m.usb_type("echo usb keys\n")
        check("a command typed on the USB keyboard runs", m.read_until("\nusb keys", STEP_TIMEOUT, start), m)
        for _ in range(5):
            m.qmp_command("input-send-event", {"events": [
                {"type": "rel", "data": {"axis": "x", "value": 20}},
                {"type": "rel", "data": {"axis": "y", "value": 10}}]})
            time.sleep(0.05)
        time.sleep(0.2)
        start = len(m.out)
        m.command("usb", "SCSI commands")
        listing = m.out[start:].decode(errors="replace")
        moved = re.search(r"mouse on port \d+: ([1-9]\d*) reports", listing)
        check("the USB mouse sends movement reports", moved is not None, m)
        typed = re.search(r"keyboard on port \d+: ([1-9]\d*) reports", listing)
        check("the keys came from the USB keyboard", typed is not None, m)
        reply = m.qmp_command("system_powerdown")
        check("QEMU pressed the power button", "return" in reply, m)
        check("the power button starts a clean shutdown", m.read_until("Power button pressed", STEP_TIMEOUT), m)
        check("the machine switches itself off", m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_pipelines(args):
    """Pipelines of the kernel's shell, with keys typed while they run."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (pipelines test)", False, m)
            return
        m.command("desktop", "The desktop has ended.")

        def prompt_after(keys):                      # they end the pipeline, and the shell goes on
            start = len(m.out)
            m.type(keys)
            return m.read_until("root:/home> ", STEP_TIMEOUT, start) and m.command("echo it goes on", "\nit goes on")

        check("a typed line goes down the pipe at once",
              m.command("cat | run upper", "(Type lines.") and m.command("first line", "FIRST LINE"), m)
        check("and the next one", m.command("second", "SECOND"), m)
        check("Ctrl+D ends the pipeline", prompt_after("\x04"), m)
        m.command("cat | grep x | run upper", "(Type lines.")
        check("Ctrl+C ends one that waits for keys", prompt_after("\x03"), m)
        m.command("run seq 1 1000000000 | cat | grep nothing", "\n")
        time.sleep(1)
        check("Ctrl+C ends a program and built-in commands", prompt_after("\x03"), m)
        check("ping's replies come down the pipe one by one",
              m.command("ping 127.0.0.1 100 | cat | grep seq", "seq=2", 10), m)
        check("Ctrl+C ends ping in a pipeline", prompt_after("\x03"), m)
        check("less shows a page of output that has no end",
              m.command("run seq 1 1000000000 | cat | less", "-- more:"), m)
        check("q ends it, and what comes before it", prompt_after("q"), m)
        m.command("run seq 1 1000000000 | less", "-- more:")
        check("and so does Ctrl+C", prompt_after("\x03"), m)
        start = len(m.out)
        m.command("ps", "\nroot:")
        listing = m.out[start:]
        check("nothing of them is left", not any(re.search(rb"\b%s\b" % n, listing) for n in
                                                 (b"seq", b"cat", b"grep", b"less", b"upper", b"ping")), m)
    finally:
        m.stop()


def test_boot_to_desktop(args):
    """What people meet first: a quiet boot to the login screen, then a
    user's desktop, and its launcher."""
    m = Machine(args)
    try:
        if not m.read_until("Hello from my kernel!", BOOT_TIMEOUT):
            check("the kernel starts (boot to desktop test)", False, m)
            return
        splash = False
        for _ in range(40):                          # the splash's background, at the left edge
            splash = splash or m.screen_pixel(5, 300) == MIDNIGHT
            if splash or b"Type help" in m.out:
                break
            m.read_until("Type help and press Enter.", 0.1)
        check("the kernel boots behind a splash screen", splash, m)
        check("the login screen starts by itself", m.read_until("Login screen started.", BOOT_TIMEOUT), m)
        m.read_until("Type help and press Enter.")
        time.sleep(1)
        start = len(m.out)
        m.command("gfx info", "Caching")
        size = re.search(r"Screen: (\d+)x(\d+)", m.out[start:].decode(errors="replace"))
        screen = (int(size.group(1)), int(size.group(2)))
        check("with only its window", m.window("Log in") is not None and not m.desktop_shows(1), m)
        m.keys("guest\twrong\n")
        time.sleep(2.5)
        check("a wrong password does not log in", m.window("Log in", 1) is not None and not m.desktop_shows(1), m)
        m.keys("guest\n")                            # the name is still there, and the password has the keys
        check("the right one does", m.desktop_shows() and m.window("Log in", 1) is None, m)
        start = len(m.out)
        m.command("windows", "\nroot:")
        listing = m.out[start:].decode(errors="replace")
        check("without any window that nobody asked for", re.search(r"\d+  [^\n]*: at ", listing) is None, m)

        # The launcher: 4 programs in a row (Applications, Calculator, Disks, Files,
        # Image Viewer, Log Viewer, Network, Settings, System Monitor, Terminal, Text
        # Editor, Web Browser, Clock), and at the left how to end.
        def program(i):
            x, y, w, h = m.panel("launcher")
            return x + 192 + 118 * (i % 4) + 59, y + 64 + 104 * (i // 4) + 40

        def ending(i):
            x, y, w, h = m.panel("launcher")
            return x + 60, y + h - 40 - 34 * (4 - i) + 16

        def click(x, y):
            m.pointer(x, y, screen, True)
            m.pointer(x, y, screen, False)
            time.sleep(0.3)

        def menu_shows():
            time.sleep(0.3)
            return m.screen_pixel(*BAR_LINE) == ACCENT and m.panel("launcher") is not None

        click(30, 14)
        check("clicking INOS opens the launcher", menu_shows(), m)
        click(700, 600)
        check("clicking elsewhere closes it", not menu_shows(), m)
        click(30, 14)
        m.keys("calc")
        time.sleep(0.3)
        click(*program(0))
        check("choosing a program starts it", m.window("Calculator") is not None, m)
        check("choosing it closes the menu", not menu_shows(), m)
        m.key("meta_l")
        check("the Windows key opens the menu", menu_shows(), m)
        m.key("esc")
        check("Esc closes it", not menu_shows(), m)
        m.key("meta_l")
        m.key("down")
        m.key("down")
        m.key("down")
        m.key("down")                                # the Clock is alone in the last row, on the second page
        m.key("ret")
        check("the arrow keys and Enter start a program", m.window("Clock") is not None, m)
        m.key("meta_l")
        m.keys("text ed")
        time.sleep(0.3)
        m.key("ret")
        check("typing searches, and Enter starts what is found", m.window("New text", 8) is not None, m)
        click(30, 14)
        click(*program(9))
        m.window("Terminal")                         # wait until it is there
        check("Terminal in the launcher opens a terminal", m.command("windows", "(focus)")
              and re.search(r"Terminal: at [^\n]*\(focus\)", m.out.decode(errors="replace")) is not None, m)
        m.keys("mkdir /tmp/typed\n")
        time.sleep(1)
        check("and what is typed goes to its shell", m.command("ls /tmp", "typed"), m)
        check("which is the user's, not root's", m.command("run ls -l /tmp", "guest"), m)
        # The dock: a click starts a program, and the next ones hide and show it.
        def editor():
            start = len(m.out)
            time.sleep(0.7)
            m.command("windows", "root:")
            m.read_until("\nroot:", 5, start + 8)
            found = re.search(r"New text: at [^\n]*", m.out[start:].decode(errors="replace"))
            return found.group(0) if found else ""

        m.command("windows raise " + m.number("New text"), "root:")
        time.sleep(0.5)
        click(*m.dock_cell(2))
        check("the dock minimises the window with the keys", "minimised" in editor(), m)
        click(*m.dock_cell(2))
        check("and brings it back", "(focus)" in editor(), m)
        m.command("windows workspace 2", "root:")
        time.sleep(0.5)
        click(*m.dock_cell(2))
        time.sleep(1.5)
        start = len(m.out)
        m.command("windows", "root:")
        m.read_until("\nroot:", 5, start + 8)
        check("where there is none it starts one", m.out[start:].count(b"New text: at") == 2, m)
        click(30, 14)
        m.pointer(*ending(3), screen, True)            # no letting go: the machine is off by then
        check("Shut down in the launcher switches the machine off", m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_user_display_server(args):
    """displaytest serve: a small display server and its client, as two
    programs, with real input."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (display server test)", False, m)
            return
        start = len(m.out)
        m.command("gfx info", "Caching")
        size = re.search(r"Screen: (\d+)x(\d+)", m.out[start:].decode(errors="replace"))
        screen = (int(size.group(1)), int(size.group(2)))
        m.command("desktop", "The desktop has ended.")  # leave the desktop: it has the screen
        time.sleep(1)
        check("a program becomes the display server", m.command("run displaytest serve 60", "displaytest: serving"), m)
        time.sleep(0.5)
        check("its client's shared pixels reach the screen", m.screen_pixel(480, 300) == (37, 99, 235), m)
        check("and the rest is the server's", m.screen_pixel(200, 600) == (15, 23, 42), m)
        m.pointer(400, 260, screen, True)
        m.pointer(400, 260, screen, False)
        time.sleep(0.5)
        check("a click goes to the client, which draws again", m.screen_pixel(480, 300) == (22, 163, 74), m)
        start = len(m.out)
        for button in ("wheel-down", "wheel-up"):
            for down in (True, False):
                m.qmp_command("input-send-event", {"events": [
                    {"type": "btn", "data": {"down": down, "button": button}}]})
            check("the server sees the %s turn" % button.replace("-", " "),
                  m.read_until("displaytest: wheel %d" % (1 if button == "wheel-down" else -1), 5, start), m)
        def key(name, down):
            m.qmp_command("input-send-event", {"events": [
                {"type": "key", "data": {"down": down, "key": {"type": "qcode", "data": name}}}]})
            time.sleep(0.05)
        key("shift", True)
        key("a", True)
        key("a", False)
        key("shift", False)
        check("it sees Shift go down", m.read_until("key 0xe1 state 1 modifiers 1 types 0", 5, start), m)
        check("Shift+A types A", m.read_until("key 0x4 state 1 modifiers 1 types 65", 5, start), m)
        check("it sees A let go", m.read_until("key 0x4 state 0 modifiers 1 types 0", 5, start), m)
        check("and Shift let go", m.read_until("key 0xe1 state 0 modifiers 0 types 0", 5, start), m)
        m.key("esc")
        check("it ends, and gives the screen back", m.read_until("displaytest: served", 10, start), m)
        time.sleep(0.5)
        check("to the text console", m.screen_pixel(screen[0] - 3, screen[1] - 3) == (30, 58, 138), m)
        # A display server that dies must not take the screen with it.
        m.command("start displaytest serve 60", "displaytest: serving")
        time.sleep(0.5)
        started = re.findall(r"Started displaytest as thread (\d+)", m.out.decode(errors="replace"))
        m.command("kill %s" % started[-1], "ended by signal 9")
        time.sleep(1)
        check("a killed display server gives it back too",
              m.screen_pixel(screen[0] - 3, screen[1] - 3) == (30, 58, 138), m)
        check("and the desktop can start again", m.command("desktop root", "root:") and m.desktop_shows(), m)
    finally:
        m.stop()


def test_graphics_card(args):
    """The same desktop on a graphics card (docs/graphics.md): it gives the screen
    back to the text console, sleeps, and may go wrong."""
    # Noon: at dawn and dusk the wallpaper changes every few minutes, also behind the bar.
    m = Machine(args + ["-vga", "virtio", "-rtc", "base=2026-12-25T12:00:00"])
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (graphics card test)", False, m)
            return
        def info(expect):
            m.settle()
            start = len(m.out)
            m.command("gfx info", "root:")
            return expect in m.out[start:].decode(errors="replace")
        def size():                                      # of what the monitor shows
            path = os.path.join(m.dir, "size.ppm")
            m.qmp_command("screendump", {"filename": path})
            with open(path, "rb") as f:
                return tuple(int(n) for n in f.read(20).split()[1:3])
        def bar():                                       # its button, before the title of a window
            return m.screen_part(0, 0, 60, 28)
        found = re.search(r"Screen: (\d+) x (\d+) pixels", m.out.decode(errors="replace"))
        plain = (int(found.group(1)), int(found.group(2)))
        screen = (1280, 800)                             # what QEMU says its monitor likes
        def console_shows():
            return size() == plain and m.screen_pixel(plain[0] - 3, plain[1] - 3) == (30, 58, 138)
        check("root can log in, with a graphics card", m.log_in("root") and m.desktop_shows(), m)
        check("the card shows the desktop, in the monitor's size", info("virtio-gpu, showing 1280 x 800") and size() == screen, m)
        check("programs hear that size", m.command("cat /proc/devices", "1280 x 800"), m)
        m.command("start clock", "Started clock")
        m.window("Clock")
        time.sleep(1)
        x, y, w, h = m.window("Clock")
        there = m.screen_part(x - 280, y + 200 + TITLE, 100, 40)
        m.pointer(x + 60, y + 12, screen, True)
        m.pointer(x - 40, y + 90, screen)
        m.pointer(x - 240, y + 212, screen)
        m.pointer(x - 240, y + 212, screen, False)
        time.sleep(1)
        check("the mouse moves a window", m.window("Clock") == (x - 300, y + 200, w, h), m)
        check("which is drawn there", m.screen_part(x - 280, y + 200 + TITLE, 100, 40) != there, m)

        before = bar()
        m.settle()
        m.type("suspend 4\r")
        time.sleep(2)
        dark = m.screen_pixel(100, 10) == (0, 0, 0)      # QEMU says in the middle that it is off
        time.sleep(4)
        check("the monitor is off while the machine sleeps", dark and before[10][:6] != bytes(6), m)
        check("and then shows the desktop again", size() == screen and bar() == before, m)

        m.command("desktop", "The desktop has ended.")
        time.sleep(1)
        check("the text console gets the screen back", console_shows() and info("virtio-gpu, off"), m)
        m.command("start displaytest serve 60", "displaytest: serving")
        time.sleep(0.5)
        check("a program becomes the display server, on the card", size() == screen and
              m.screen_pixel(480, 300) == (37, 99, 235), m)
        started = re.findall(r"Started displaytest as thread (\d+)", m.out.decode(errors="replace"))
        m.command("kill %s" % started[-1], "ended by signal 9")
        time.sleep(1)
        check("killed, it gives the screen back too", console_shows(), m)

        # The card goes wrong: the CPU draws from then on.
        m.command("desktop root", "root:")
        check("the desktop starts again", m.desktop_shows() and size() == screen, m)
        listed = len(m.out)
        m.command("drivers", "virtio-gpu: 0 strikes")
        where = re.search(r"(\w\w:\w\w\.\w)  1af4:1050", m.out[listed:].decode(errors="replace")).group(1)
        cut = m.command("drivers cut " + where, "is cut off")
        time.sleep(1)
        # From the log: another CPU says it, maybe in the middle of the shell's prompt.
        check("cut the card off", cut and m.command("run logs", "going on without the graphics card"), m)
        check("the desktop still shows", size() == plain and bar() == before, m)
        m.command("desktop", "The desktop has ended.")
        m.command("desktop root", "root:")
        check("and starts without it", m.desktop_shows() and info("Graphics card: none") and size() == plain, m)
    finally:
        m.stop()

    # The last thing a kernel says must be on the screen, whoever had it.
    m = Machine(args + ["-vga", "virtio"])
    try:
        check("boots with a graphics card", m.read_until("Type help and press Enter.", BOOT_TIMEOUT), m)
        time.sleep(2)
        m.settle()
        m.type("panic call\r")
        m.read_until("System halted.", 30)
        time.sleep(0.5)
        check("a panic takes the screen from the card", m.screen_pixel(1020, 5) == MIDNIGHT and
              m.screen_pixel(500, 380) in (MIDNIGHT, FROST), m)
    finally:
        m.stop()


def test_acpi_reset(args):
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (reset test)", False, m)
            return
        check("reboot uses the ACPI reset register",
              m.command("reboot", "through the ACPI reset register"), m)
        # With -no-reboot, QEMU ends when the machine resets.
        check("the machine resets", m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_desktop(args):
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (desktop test)", False, m)
            return
        start = len(m.out)
        m.command("gfx info", "Caching")
        size = re.search(r"Screen: (\d+)x(\d+)", m.out[start:].decode(errors="replace"))
        screen = (int(size.group(1)), int(size.group(2)))
        check("root can log in", m.log_in("root"), m)
        m.command("start clock", "Started clock")
        m.window("Clock")
        m.command("start wintest ui 60", "Started wintest")
        time.sleep(2)
        win = m.window("wintest ui")
        check("a toolkit program opened a window", win is not None, m)
        if win is None:
            return
        x, y, w, h = win
        # The toolkit's face colour, inside the window, on the real screen.
        colour = m.screen_pixel(x + 3 + w - 6, y + TITLE + h - 6)
        check("the program's shared pixels reach the screen", colour == FROST, m)

        # Keys go to the window with the focus, and there to the text box.
        for ch in "madebyui":
            m.key(ch)
        m.key("ret")
        time.sleep(1)
        check("typing in a toolkit text box reaches the program", m.command("cat /tmp/typed.txt", "\nmadebyui"), m)

        # Click its Save button (12 px from the right, 40 down, 80 x 28).
        bx, by = x + 3 + w - 12 - 40, y + TITLE + 40 + 14
        m.pointer(bx, by, screen, True)
        m.pointer(bx, by, screen, False)
        time.sleep(1)
        check("clicking a toolkit button reaches the program", m.command("cat /tmp/typed.txt", "madebyui clicked"), m)

        # Drag its resize corner 60 pixels right and 30 down.
        gx, gy = x + w + 6 - 4, y + TITLE + h + 3 - 4
        m.pointer(gx, gy, screen, True)
        m.pointer(gx + 30, gy + 15, screen)
        m.pointer(gx + 60, gy + 30, screen)
        m.pointer(gx + 60, gy + 30, screen, False)
        time.sleep(1.5)
        after = m.window("wintest ui")
        check("dragging the corner resized the window",
              after is not None and after[2] == w + 60 and after[3] == h + 30, m)

        # Its left edge: the right one stays where it was.
        x, y, w, h = after
        m.pointer(x + 1, y + 70, screen, True)
        m.pointer(x + 20, y + 75, screen)
        m.pointer(x + 41, y + 80, screen)
        m.pointer(x + 41, y + 80, screen, False)
        time.sleep(1.5)
        check("dragging the left edge resizes it from there", m.window("wintest ui") == (x + 40, y, w - 40, h), m)
        # A corner, from just outside the frame.
        m.pointer(x + 40 - 2, y - 2, screen, True)
        m.pointer(x + 20, y + 5, screen)
        m.pointer(x + 40 - 32, y + 8, screen)
        m.pointer(x + 40 - 32, y + 8, screen, False)
        time.sleep(1.5)
        check("and the top left corner both ways", m.window("wintest ui") == (x + 10, y + 10, w - 10, h - 10), m)
        # The close box works when it is let go: somewhere else, nothing happens.
        x, y, w, h = x + 10, y + 10, w - 10, h - 10
        bx, by = x + w + 6 - 16 - 5 + 2, y + 9
        m.pointer(bx - 60, by, screen)
        plain = m.screen_pixel(bx, by)
        m.pointer(bx + 9, by + 7, screen)
        over = m.screen_pixel(bx, by)
        m.pointer(bx + 9, by + 7, screen, True)
        held = m.screen_pixel(bx, by)
        check("a box shows the pointer, and that it is held", len({plain, over, held}) == 3, m)
        m.pointer(bx - 60, by + 60, screen)
        m.pointer(bx - 60, by + 60, screen, False)
        time.sleep(1)
        check("a press on the close box can be taken back", m.window("wintest ui", 1) == (x, y, w, h), m)

        # Minimise the clock with its box, then bring it back from the dock.
        cx, cy, cw, ch = m.window("Clock")
        m.pointer(cx + cw + 6 - 16 - 5 - 16 - 5 + 8, cy + 12, screen, True)
        m.pointer(cx + cw + 6 - 16 - 5 - 16 - 5 + 8, cy + 12, screen, False)
        time.sleep(0.5)
        check("the minimise box minimises", m.command("windows", "Clock: at %d,%d, %d x %d pixels, minimised" % (cx, cy, cw, ch)), m)
        cell = m.dock_cell(4)                        # the first window that opened, after the programs
        m.pointer(*cell, screen, True)
        m.pointer(*cell, screen, False)
        time.sleep(0.5)
        start = len(m.out)
        m.command("windows", "root:")
        m.read_until("\nroot:", 5, start + 5)
        listing = m.out[start:].decode(errors="replace")
        check("its place in the dock brings it back", "Clock: at" in listing and "minimised" not in listing, m)
        check("the compositor counts its frames", m.command("gfx stats", "frames in the last second"), m)

        # A text box with "naïve" in it: to the left, twice, and the ï goes.
        m.command("start sh /tests/utf8.sh", "Started sh")
        time.sleep(2)
        for key in ("left", "left", "backspace", "y", "ret"):
            m.key(key)
        time.sleep(1)
        check("a text box edits whole characters", m.command("cat /tmp/typed.txt", "\nnayve"), m)
    finally:
        m.stop()


def test_terminal(args):
    """The terminal window: a program with /bin/sh on a pseudo-terminal."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (terminal test)", False, m)
            return
        start = len(m.out)
        m.command("gfx info", "Caching")
        size = re.search(r"Screen: (\d+)x(\d+)", m.out[start:].decode(errors="replace"))
        screen = (int(size.group(1)), int(size.group(2)))
        check("root can log in (terminal test)", m.log_in("root"), m)
        m.command("start terminal", "Started terminal")
        time.sleep(1.5)
        win = m.window("Terminal")
        check("the terminal opens its window", win is not None and win[2:] == (640, 384), m)
        if win is None:
            return
        x, y, w, h = win
        check("in the desktop's colours", m.screen_pixel(x + 3 + w - 40, y + TITLE + 200) == MIDNIGHT, m)

        m.keys("mkdir /tmp/one\n")
        m.key("up")                                  # the line again
        m.key("backspace")
        m.key("backspace")
        m.key("backspace")
        m.keys("two\n")
        m.key("up")
        m.key("home")
        m.key("delete")
        m.keys("m\n")                                # and unchanged: it fails, but harmlessly
        time.sleep(1)
        start = len(m.out)
        m.command("ls /tmp", "two")
        check("typing, history and editing work", b"one" in m.out[start:], m)
        m.keys("sleep 500\n")
        time.sleep(1)
        m.control("c")
        m.keys("mkdir /tmp/three\n")
        time.sleep(1)
        check("Ctrl+C ends a program in it", m.command("ls /tmp", "three"), m)
        m.keys("sleep 500\n")
        time.sleep(1)
        m.control("z")
        m.keys("mkdir /tmp/paused\n")
        time.sleep(1)
        check("Ctrl+Z stops one, and the shell goes on", m.command("ls /tmp", "paused"), m)
        m.keys("fg\n")
        time.sleep(1)
        m.keys("mkdir /tmp/ignored\n")                  # for sleep, which does not read it
        time.sleep(1)
        start = len(m.out)
        m.command("ls /tmp", "paused")
        check("fg gives it the terminal again", b"ignored" not in m.out[start:], m)
        m.control("c")
        time.sleep(1)
        m.keys("cat\n")
        time.sleep(0.5)
        m.control("d")
        m.keys("mkdir /tmp/four\n")
        time.sleep(1)
        check("Ctrl+D ends its input", m.command("ls /tmp", "four"), m)

        # Copy "copyme" by a double click, and paste it as a directory's name.
        m.control("l")                               # a clear screen: it prints on the second row
        m.keys("echo copyme\n")
        time.sleep(1)
        screen, cx, cy = (1280, 800), x + 3 + 8 * 3, y + TITLE + 16 * 1 + 8     # what echo printed
        for _ in range(2):
            m.pointer(cx, cy, screen, True)
            m.pointer(cx, cy, screen, False)
        m.combo("ctrl", "shift", "c")
        m.keys("mkdir /tmp/x")
        m.combo("ctrl", "shift", "v")
        time.sleep(0.5)
        m.key("ret")
        time.sleep(1)
        check("text is copied and pasted in the terminal", m.command("ls /tmp", "xcopyme"), m)

        # The wheel looks back: the note about that is at the bottom right.
        m.keys("ls /bin\n")
        time.sleep(1)
        note = (x + 3 + w - 4, y + TITLE + h - 15)
        before = m.screen_pixel(*note)
        m.pointer(x + 100, y + 100, screen)
        m.wheel(-2)
        time.sleep(0.5)
        looking = m.screen_pixel(*note)
        m.wheel(2)
        time.sleep(0.5)
        check("the wheel looks back, and returns", before != looking and m.screen_pixel(*note) == before, m)

        m.command("windows resize Terminal 480 200", "root:")
        time.sleep(1)
        check("it takes a new size", (m.window("Terminal") or (0, 0, 0, 0))[2:] == (480, 200), m)
        m.keys("exit\n")
        time.sleep(1)
        check("exit closes the window", m.window("Terminal", 1) is None, m)

        m.command("start terminal sleep 77", "Started terminal")
        time.sleep(1.5)
        x, y, w, h = m.window("Terminal")
        cx, cy = x + w + 6 - 16 - 5 + 8, y + 12
        m.pointer(cx, cy, screen, True)
        m.pointer(cx, cy, screen, False)
        time.sleep(1.5)
        start = len(m.out)
        m.command("ps", "desktop")
        m.read_until("\nroot:", 5, start)
        check("its close box closes it, and ends what ran in it",
              m.window("Terminal", 1) is None and re.search(rb"  sleep\r?\n", m.out[start:]) is None, m)
    finally:
        m.stop()


def test_widgets(args):
    """The toolkit's widgets, dialogs and clipboard, in /bin/widgets."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (widgets test)", False, m)
            return
        check("root can log in (widgets test)", m.log_in("root"), m)
        m.command("start widgets", "Started widgets")
        time.sleep(1.5)
        m.command("windows move Widgets 300 100", "root:")
        time.sleep(0.5)
        screen, x, y = (1280, 800), 300 + 3, 100 + TITLE
        accent = ACCENT
        check("the window with all widgets opens", m.window("Widgets") is not None, m)

        def click(at_x, at_y):
            m.pointer(x + at_x, y + at_y, screen, True)
            m.pointer(x + at_x, y + at_y, screen, False)
            time.sleep(0.3)

        def pixel(at_x, at_y):
            return m.screen_pixel(x + at_x, y + at_y)

        # Copy the first line, and paste it at the end, after "typed ".
        m.combo("shift", "end")
        check("Shift and End select a line", pixel(20, 38) == accent, m)
        m.control("c")
        m.combo("ctrl", "end")
        m.keys("typed ")
        m.control("v")
        time.sleep(0.5)
        # File, Save as, a name.
        click(20, 10)
        click(30, 22 + 30)
        time.sleep(0.7)
        check("Save as opens a dialog", m.window("Save as") is not None, m)
        click(396, 45)
        check("the window behind it does not take a click", pixel(396, 45) != accent, m)
        m.keys("/tmp/saved.txt\n")
        time.sleep(0.7)
        check("text is selected, copied, pasted and saved",
              m.command("cat /tmp/saved.txt", "typed Text over many lines."), m)
        click(20, 10)
        click(30, 22 + 30)
        time.sleep(0.7)
        m.key("ret")                                  # the same name again
        time.sleep(0.5)
        check("it asks before a file is replaced", m.window("Replace the file?") is not None, m)
        m.key("esc")
        m.key("esc")
        time.sleep(0.5)
        check("Esc closes both dialogs", m.window("Save as", 1) is None, m)

        click(396, 45)
        check("a click turns a check box on", pixel(391, 39) == accent, m)
        click(396, 90 + 48 + 11)
        check("and one radio button on", pixel(392, 149) == accent, m)
        check("and the other off", pixel(392, 125) != accent, m)
        m.pointer(x + 388 + 65, y + 181, screen, True)
        m.pointer(x + 388 + 130, y + 181, screen)
        m.pointer(x + 388 + 130, y + 181, screen, False)
        time.sleep(0.3)
        check("a slider follows the mouse, and the bar the slider", pixel(388 + 110, 207) == accent, m)

        # The list: the wheel, then a line of what came into view.
        m.pointer(x + 450, y + 320, screen)
        m.wheel(3)
        time.sleep(0.3)
        click(430, 290)
        click(388 - 60, 400 - 32 - 18)                # Rename
        time.sleep(0.5)
        check("Rename opens its dialog", m.window("Rename") is not None, m)
        m.keys("moon\n")
        time.sleep(0.5)
        check("Enter closes it", m.window("Rename", 1) is None, m)

        # Tabs: List, and Drop-downs with two of those.
        click(388 + 130, 222 + 12)
        check("a click on a tab shows its page", pixel(388 + 80, 222 + 24) == accent and pixel(388 + 20, 340) == FROST, m)
        m.combo("ctrl", "tab")
        time.sleep(0.3)
        check("Ctrl+Tab goes to the next page", pixel(388 + 20, 222 + 24) == accent and pixel(388 + 20, 340) != FROST, m)
        m.combo("ctrl", "shift", "tab")
        time.sleep(0.3)
        check("and with Shift back", pixel(388 + 80, 222 + 24) == accent, m)
        small = pixel(442 + 90, 256 + 60)
        click(442 + 40, 256 + 13)
        check("a click drops a list down", pixel(442 + 80, 256 + 28 + 2 + 9) == accent, m)
        m.key("down")
        m.key("down")
        time.sleep(0.3)
        check("the arrows move in it", pixel(442 + 80, 256 + 28 + 2 + 18 * 2 + 9) == accent, m)
        m.key("esc")
        time.sleep(0.3)
        check("Esc closes it", pixel(442 + 90, 256 + 60) == small and
              pixel(442 + 80, 256 + 28 + 2 + 18 * 2 + 9) != accent, m)
        before = m.screen_part(x + 443, y + 257, 80, 24)
        click(442 + 40, 256 + 13)
        click(442 + 40, 256 + 28 + 2 + 18 * 2 + 9)
        check("a click in it chooses", m.screen_part(x + 443, y + 257, 80, 24) != before, m)

        # Undo: in the text, and one step for each word.
        def saved(name):
            click(20, 10)
            click(30, 22 + 30)
            time.sleep(0.7)
            m.keys("/tmp/%s.txt\n" % name)
            time.sleep(0.7)
            start = len(m.out)
            m.command("cat /tmp/%s.txt" % name, "alpha")
            m.read_until("\nroot:", 5, m.out.rfind(b"alpha"))
            return m.out[start:].decode(errors="replace")

        click(396, 45)                                # not read only any more
        click(200, 200)
        m.combo("ctrl", "end")
        m.keys("alpha beta")
        m.control("z")
        text = saved("undone")
        check("Ctrl+Z takes the last word back", "alpha" in text and "beta" not in text, m)
        m.control("y")
        check("Ctrl+Y brings it again", "alpha beta" in saved("redone"), m)
    finally:
        m.stop()


def test_windows(args):
    """Arranging windows: the mouse, the keys, workspaces."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (windows test)", False, m)
            return
        check("root can log in (windows test)", m.log_in("root"), m)
        m.command("start terminal", "Started terminal")
        time.sleep(1.5)
        m.command("start wintest ui 600", "Started wintest")
        time.sleep(1.5)
        screen = (1280, 800)
        name, own = "wintest ui", (300, 200, 360, 120)
        full, left, right = (0, 28, 1274, 671), (0, 28, 634, 671), (640, 28, 634, 671)     # the dock is below
        m.command("windows move %s 300 200" % m.number(name), "root:")

        def now():
            time.sleep(1)
            return m.window(name, 1)

        def click(x, y):
            m.pointer(x, y, screen, True)
            m.pointer(x, y, screen, False)

        def drag(*places):
            m.pointer(*places[0], screen, True)
            for place in places[1:]:
                m.pointer(*place, screen)
            m.pointer(*places[-1], screen, False)

        def focus():
            """The title of the window with the keys, or None."""
            start = len(m.out)
            time.sleep(0.5)
            m.command("windows", "root:")
            m.read_until("\nroot:", 5, start + 8)
            found = re.search(r"\d+  ([^\n:]*): at [^\n]*\(focus\)", m.out[start:].decode(errors="replace"))
            return found and found.group(1)

        check("a window to arrange", now() == own, m)
        x, y, w, h = own
        click(x + w + 6 - 2 * 21 + 8, y + 12)
        check("its box maximises it", now() == full, m)
        click(1280 - 2 * 21 + 8, 28 + 12)
        check("and brings back its own size and place", now() == own, m)
        for _ in range(2):
            click(x + 150, y + 12)
        check("a double click on the title maximises too", now() == full, m)
        drag((640, 40), (640, 60), (640, 200), (640, 300))
        at = now()
        check("dragging it away gives its own size, under the pointer",
              at is not None and at[2:] == own[2:] and at[0] < 640 < at[0] + w and at[1] < 300 < at[1] + TITLE, m)
        x, y, w, h = at
        drag((x + 100, y + 12), (x + 80, y + 12), (200, 400), (0, 400))
        check("dragged to the left edge, it fills that half", now() == left, m)
        m.combo("meta_l", "right")
        check("the Windows key and an arrow bring it back", now() == at, m)
        m.combo("meta_l", "right")
        check("and to the right half", now() == right, m)
        m.combo("meta_l", "up")
        check("and to a quarter", now() == (640, 28, 634, 319), m)
        m.combo("meta_l", "up")
        check("and to the whole screen", now() == full, m)
        m.combo("meta_l", "down")
        check("and back again", now() == at, m)
        check("the launcher did not open meanwhile", m.screen_pixel(*BAR_LINE) != ACCENT, m)
        m.command("windows move %s 300 200" % m.number(name), "root:")
        check("the windows command moves it", now() == own, m)      # before the mouse goes there
        m.pointer(300 + 366 - 2, 200 + 153 - 2, screen, True)
        m.pointer(300 + 366 + 58, 200 + 153 + 38, screen)
        check("a window follows while its corner is dragged", now() == (300, 200, 420, 160), m)
        m.pointer(300 + 366 - 2, 200 + 153 - 2, screen)
        m.pointer(300 + 366 - 2, 200 + 153 - 2, screen, False)
        check("and back", now() == own, m)

        m.combo("alt", "tab")
        check("Alt+Tab goes to the window before", focus() == "Terminal", m)
        m.combo("alt", "tab")
        check("and back", focus() == name, m)
        m.combo("meta_l", "d")
        check("Windows+D shows the desktop", focus() is None, m)
        m.combo("meta_l", "d")
        check("and the windows again", focus() == name, m)
        m.combo("meta_l", "2")
        check("another workspace is empty", focus() is None and m.screen_pixel(500, 250) != FROST, m)
        m.combo("ctrl", "alt", "t")
        time.sleep(1.5)
        check("Ctrl+Alt+T opens a terminal there", focus() == "Terminal" and b", workspace 2 (focus)" in m.out, m)
        m.combo("alt", "f4")
        check("Alt+F4 closes it", focus() is None, m)
        click(1280 - 60 - 4 * 22 + 8, 14)          # left of the button for quick settings
        check("a click on the bar goes back to the first", focus() == name, m)
        m.combo("meta_l", "shift", "3")
        check("a window can be sent to another one", focus() == "Terminal" and b", workspace 3" in m.out, m)

        # The border is as thick around the bottom corners as beside them.
        m.command("windows move Terminal 100 60", "root:")
        time.sleep(1)
        x, y, w, h = m.window("Terminal")
        low, right = y + TITLE + h, x + 3 + w                    # just outside the drawing area
        inside = [m.screen_pixel(*at) for at in ((x + 3, low - 1), (right - 1, low - 1))]
        beside = [m.screen_pixel(*at) for at in ((x + 20, low + 1), (right - 20, low + 1))]
        check("the drawing area's bottom corners are round too", inside == beside and MIDNIGHT not in inside, m)

        # Shadows and glass mix with what is under them: after many small changes
        # the screen must look as if it was drawn at once. (The clock is further right.)
        def looks(terminal_at=None):
            if terminal_at:
                m.command("windows move Terminal %d %d" % terminal_at, "root:")
            time.sleep(1)
            return m.screen_part(0, 0, 1000, 800)

        # The bar's clock, and the wallpaper at dawn and dusk, change on the minute. The
        # pictures below must all be from the same one.
        second = time.time() % 60
        if second > 35:
            time.sleep(62 - second)
        m.pointer(990, 790, screen)
        before = looks((100, 60))
        moved = looks((330, 340))                    # partly under the dock
        m.combo("meta_l", "2")
        time.sleep(0.5)
        m.combo("meta_l", "1")
        check("the dock's glass shows it as if drawn at once", looks() == moved, m)
        check("a window that moves leaves nothing behind", moved != before and looks((100, 60)) == before, m)
        m.key("meta_l")
        opened = looks()
        under = looks((130, 90))
        m.key("esc")
        m.key("meta_l")
        check("glass shows what moves under it", under != opened and looks() == under, m)
        m.key("esc")
        check("and closing it leaves nothing", looks((100, 60)) == before, m)
    finally:
        m.stop()


def test_drag(args):
    """Dragging text and files between windows."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (drag test)", False, m)
            return
        check("root can log in (drag test)", m.log_in("root"), m)
        m.command("start wintest drag 600", "Started wintest")
        m.command("start terminal", "Started terminal")
        m.command("start widgets", "Started widgets")
        time.sleep(2)
        m.command("windows move Terminal 20 560", "root:")
        m.command("windows move Widgets 300 100", "root:")
        m.command("windows move dragtest 20 100", "root:")
        time.sleep(0.5)
        check("three windows to drag between", all(m.window(t) for t in ("Terminal", "Widgets", "dragtest")), m)
        screen, accent = (1280, 800), ACCENT
        wx, wy = 300 + 3, 100 + TITLE                    # the drawing area of Widgets,
        tx, ty = 20 + 3, 560 + TITLE                     # of the terminal,
        source = (20 + 3 + 100, 100 + TITLE + 50)        # and the middle of wintest's

        def drag(start, end, drop=True):
            """Drag; True if what the pointer carries shows that it may be dropped."""
            m.pointer(*start, screen, True)
            m.pointer(start[0] + 8, start[1] + 3, screen)
            time.sleep(0.2)
            m.pointer((start[0] + end[0]) // 2, (start[1] + end[1]) // 2, screen)
            m.pointer(*end, screen)
            time.sleep(0.4)
            welcome = m.screen_pixel(end[0] + 14 + 3, end[1] + 14 + 3) == accent
            if drop:
                m.pointer(*end, screen, False)
                time.sleep(0.5)
            return welcome

        # In the text area: its first line, to the end. Then a planet after it.
        m.combo("ctrl", "home")
        m.combo("shift", "end")
        check("selected text can be dragged", drag((wx + 40, wy + 46), (wx + 30, wy + 118)), m)
        check("and a line of a list", drag((wx + 420, wy + 283), (wx + 350, wy + 118)), m)

        # Typed in the terminal, and from there into the text.
        m.pointer(tx + 100, ty - 12, screen, True)
        m.pointer(tx + 100, ty - 12, screen, False)
        m.control("l")
        m.keys("echo fromsh\n")
        time.sleep(1)
        for _ in range(2):
            m.pointer(tx + 20, ty + 24, screen, True)
            m.pointer(tx + 20, ty + 24, screen, False)
        check("the terminal's text too", drag((tx + 20, ty + 24), (wx + 350, wy + 118)), m)
        for at in ((20, 10), (30, 22 + 30)):          # File, Save as
            m.pointer(wx + at[0], wy + at[1], screen, True)
            m.pointer(wx + at[0], wy + at[1], screen, False)
            time.sleep(0.5)
        m.keys("/tmp/dragged.txt\n")
        time.sleep(1)
        start = len(m.out)
        check("it all went where it was dropped", m.command("cat /tmp/dragged.txt", "lines.Venusfromsh"), m)
        check("and moved within one text", m.out[start:].count(b"over many lines.") == 1, m)

        # A window that takes nothing.
        check("a window can refuse", not drag((wx + 420, wy + 283), source), m)
        check("and then gets nothing", m.command("cat /tmp/drag.txt", "over, kind 1") and
              b"\ndropped" not in m.out, m)

        # Files.
        drag(source, (wx + 100, wy + 80), drop=False)
        m.key("esc")
        m.pointer(wx + 100, wy + 80, screen, False)
        time.sleep(0.5)
        check("Esc ends a drag", m.command("cat /tmp/drag.txt", "ended 0") and m.window("Widgets", 1) is not None, m)
        check("a file can be dragged", drag(source, (wx + 100, wy + 80)), m)
        check("a program can open what is dropped", m.window("it's here.txt") is not None, m)
        check("and the window it came from hears of it", m.command("cat /tmp/drag.txt", "ended 1"), m)
        m.pointer(tx + 100, ty - 12, screen, True)
        m.pointer(tx + 100, ty - 12, screen, False)
        m.keys("cp ")
        drag(source, (tx + 100, ty + 60))
        m.keys("/tmp/copied\n")
        time.sleep(1)
        check("the terminal types a file's name in quotes", m.command("cat /tmp/copied", "found it"), m)
    finally:
        m.stop()


def test_small_apps(args):
    """The calculator, the image viewer and the system monitor."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (small apps test)", False, m)
            return
        check("guest can log in (small apps test)", m.log_in("guest"), m)
        screen = (1280, 800)

        def click(x, y, button="left"):
            m.pointer(x, y, screen)
            for down in (True, False):
                m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": button}}]})
                time.sleep(0.05)
            time.sleep(0.4)

        def text_at(x, y, w, h):                     # has something been written there?
            rows = m.screen_part(x, y, w, h)
            return len(set(rows[r][i:i + 3] for r in range(h) for i in range(0, 3 * w, 3))) > 1

        # The calculator: with the keys, then its buttons.
        m.launch("calc")
        at = m.window("Calculator", 8)
        check("the calculator opens", at is not None, m)
        if at is None:
            return
        time.sleep(0.5)
        x, y = at[0] + 3, at[1] + TITLE
        check("there is no history yet", not text_at(x + 20, y + 16, 150, 14), m)
        m.keys("12.5-0.5\n")
        time.sleep(0.5)
        check("Enter works it out, and the list has it", text_at(x + 20, y + 16, 150, 14), m)
        # What it says goes over the clipboard to a file: 12, then "+ 30 =" with the buttons.
        for column, row in ((4, 3), (2, 3), (0, 4), (4, 4)):        # + 3 0 =
            click(x + 12 + 62 * column + 28, y + 452 - 12 - 194 + 40 * row + 17)
        m.control("a")
        m.control("c")
        m.launch("text ed")
        check("the editor opens beside it", m.window("New text", 8) is not None, m)
        m.control("v")
        time.sleep(0.4)
        m.control("s")
        time.sleep(0.8)
        m.control("a")
        m.keys("/tmp/answer.txt\n")
        time.sleep(0.8)
        check("12 + 30 with the buttons is 42", m.command("cat /tmp/answer.txt", "\n42"), m)

        # It has no permission at all, and still remembers what the user chose.
        def degrees(wanted):
            m.command("windows raise Calculator", "root:")
            here = m.window("Calculator")
            click(here[0] + 3 + 332 - 12 - 88 + 8, here[1] + TITLE + 246 - 30 + 12)
            return m.command("cat /home/guest/.settings/calculator", "degrees = " + wanted)

        check("the calculator's setting is saved", degrees("on"), m)
        m.combo("alt", "f4")
        time.sleep(0.8)
        m.launch("calc")
        check("and is there when it opens again", m.window("Calculator", 8) is not None and degrees("off"), m)

        # The image viewer, with the file that it opens.
        m.command("start app open /pictures/sunset.bmp", "Started app")
        at = m.window("sunset.bmp", 8)
        check("a picture opens in the Image Viewer", at is not None, m)
        if at is None:
            return
        time.sleep(0.7)
        x, y, w, h = at[0] + 3, at[1] + TITLE, at[2], at[3]
        middle = (x + w // 2, y + 44 + (h - 44 - 26) // 2)          # of the view
        m.pointer(5, 700, screen)
        edge = (middle[0] - 300, middle[1])          # beside it: it is 480 wide
        check("it is as large as it is", m.screen_pixel(*edge) == (255, 255, 255) and
              m.screen_pixel(middle[0] - 236, middle[1]) != (255, 255, 255), m)
        m.key("equal")
        m.key("equal")
        time.sleep(0.5)
        check("+ makes it larger", m.screen_pixel(*edge) != (255, 255, 255), m)
        m.key("0")
        m.key("r")
        time.sleep(0.5)
        check("R turns it", m.screen_pixel(middle[0] - 200, middle[1]) == (255, 255, 255) and
              m.screen_pixel(middle[0], middle[1] - 200) != (255, 255, 255), m)
        m.key("right")
        check("the arrows show the others in the folder", m.window("badge.bmp") is not None, m)

        # The system monitor ends a program.
        m.launch("clock")
        check("the clock opens", m.window("Clock", 8) is not None, m)
        m.launch("system")
        at = m.window("System Monitor", 8)
        check("the system monitor opens", at is not None, m)
        if at is None:
            return
        time.sleep(2.5)
        x, y = at[0] + 3, at[1] + TITLE
        clock = m.process("clock")
        page = lambda i: click(x + 60, y + 44 + 30 * i + 15)            # at the left
        row = lambda i, top=146: (x + 186 + 60, y + top + 28 * i + 14)  # of a page's table
        button = (x + 900 - 14 - 62, y + 44 + 26)
        # The page Performance: a card for each part, and the chosen one in large.
        page(1)
        time.sleep(1.5)
        graph = (x + 186 + 224 + 12, y + 96 + 52)
        large = lambda: m.screen_part(graph[0], graph[1] - 52, 300, 28)
        cpu = large()
        cpus = int(args[args.index("-smp") + 1])
        middle = lambda: m.screen_part(graph[0], graph[1] + 4, 120, 16)
        one = middle()
        click(*button)
        time.sleep(1.2)
        check("Performance has a graph for each processor", cpus == 1 or middle() != one, m)
        click(*button)
        click(x + 186 + 100, y + 96 + 64 + 32)
        time.sleep(1.2)
        check("Memory shows what memory is used for", large() != cpu and text_at(graph[0], y + 600 - 6 - 178, 300, 60), m)
        m.key("end")                                 # the last card: the network
        time.sleep(1.2)
        check("End goes to the last card", large() != cpu and text_at(graph[0] + 260, y + 600 - 6 - 104, 150, 80), m)
        # A click on a column's head sorts the table by it.
        page(3)
        time.sleep(0.5)
        first = lambda: m.screen_part(x + 186 + 34, y + 126 + 4, 90, 20)
        click(x + 186 + 30, y + 96 + 15)
        down = first()
        click(x + 186 + 30, y + 96 + 15)
        check("a column's head sorts by it, and then the other way", first() != down, m)
        # The search finds the clock. Guest may end it, because it started as their program.
        page(0)
        m.control("f")
        m.keys("clock")
        time.sleep(0.5)
        check("the search leaves only what was asked for", text_at(row(1)[0], row(1)[1] - 8, 60, 16) and
              not text_at(row(6)[0], row(6)[1] - 8, 60, 16), m)
        click(*row(1))
        m.key("delete")
        time.sleep(0.7)
        check("Delete asks before it ends a program", m.window("End a program") is not None and clock is not None, m)
        m.key("tab")
        m.key("ret")
        time.sleep(1)
        check("and then ends the chosen one", m.process("clock") is None and m.process("calculator") is not None, m)
        m.key("esc")
        time.sleep(0.5)
        total = lambda: text_at(x + 186 + 520, y + 96 + 2, 55, 20)       # of all processors: only the first page has it there
        check("Escape shows all of them again", text_at(row(6)[0], row(6)[1] - 8, 60, 16) and total(), m)
        m.combo("ctrl", "shift", "tab")              # from the first page to the last: Messages
        time.sleep(1.2)
        check("Ctrl+Shift+Tab goes to another page", not total(), m)
    finally:
        m.stop()


def test_logs(args):
    """The system log: the Log Viewer, System Monitor's page about messages, and the files."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (log test)", False, m)
            return
        check("guest can log in (log test)", m.log_in("guest"), m)
        screen = (1280, 800)
        m.command("start hello", "root:")
        check("what a program prints is in the log", m.command("run logs -p hello", "Hello"), m)
        check("a user sees the kernel's messages", m.command("run su -c logs guest", " acpi: "), m)
        m.command("run logs write -l error -t test The first trouble", "root:")

        def row(i, w=200):                           # a line of the Log Viewer: its dot and time
            return m.screen_part(x + 12, y + 28 + 8 + 28 + 6 + 22 + 6 + 21 * i, w, 16)

        def blank(part):
            return len(set(line[i:i + 3] for line in part for i in range(0, len(line), 3))) <= 1

        # The Log Viewer, only with errors that have a word in them.
        m.launch("log v")
        at = m.window("Log Viewer", 8)
        check("the Log Viewer opens", at is not None, m)
        if at is None:
            return
        time.sleep(1.5)
        x, y = at[0] + 3, at[1] + TITLE
        m.pointer(5, 700, screen)
        check("it has a list full of messages", not blank(row(0)) and not blank(row(10)), m)
        m.control("f")
        m.keys("first trouble")
        time.sleep(1)
        check("a word finds the one that has it", not blank(row(0)) and blank(row(1)), m)
        m.control("a")
        m.keys("trouble")
        m.command("run logs write -l warning -t test More trouble", "root:")
        time.sleep(1.5)
        check("and a new one comes by itself", not blank(row(1)) and blank(row(2)), m)

        # System Monitor has only what went wrong, the newest first, and opens the rest.
        m.combo("alt", "f4")
        m.launch("system")
        at = m.window("System Monitor", 8)
        check("the system monitor opens (log test)", at is not None, m)
        if at is None:
            return
        x, y = at[0] + 3, at[1] + TITLE
        m.pointer(x + 60, y + 44 + 30 * 5 + 15, screen)
        for down in (True, False):
            m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": "left"}}]})
            time.sleep(0.05)
        time.sleep(1.5)
        part = lambda i: m.screen_part(x + 186 + 34, y + 126 + 28 * i + 4, 300, 20)
        check("its page Messages has the warnings and errors", not blank(part(0)) and not blank(part(1)), m)
        before = part(0)
        m.command("run logs write -l error -t test One that is quite another", "root:")
        time.sleep(2)
        check("the newest comes first", part(0) != before and part(1) == before, m)
        button = (x + 900 - 14 - 62, y + 44 + 26)
        m.pointer(*button, screen)
        for down in (True, False):
            m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": "left"}}]})
            time.sleep(0.05)
        check("Open log opens the Log Viewer", m.window("Log Viewer", 8) is not None, m)

        # A crash is about the program, for its user; and all of it is on the disk.
        m.command("run su -c crash guest", "root:")
        check("a crash is logged as the program's", m.command("run su -c logs guest", " error   crash["), m)
        time.sleep(2)
        check("and is on the disk", m.command("cat /var/log/user-1000.log", " error crash "), m)
        check("with the system's messages in another file", m.command("cat /var/log/system.log", "The first trouble"), m)
    finally:
        m.stop()


def png(width, height, colour):
    """A PNG file, all in one colour."""
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress((b"\0" + bytes(colour) * width) * height)) + chunk(b"IEND", b""))


class Site(http.server.BaseHTTPRequestHandler):
    """The web server for test_browser."""
    asked = []
    PAGES = {
        "/": "<title>First</title><a href='sent%20on'>To the second page</a><p><img src='red.png'><p>" +
             "<p>Words to scroll past." * 60 + "<p><img src='green.png' alt='missing'>",
        "/files": "<title>Files</title><a href='file:///etc/passwd'>A file of yours</a>",
    }

    def do_GET(self):
        self.asked.append((self.path, dict(self.headers)))
        kind, body, extra = "text/html", self.PAGES.get(self.path, "").encode(), {}
        if self.path == "/red.png":
            kind, body = "image/png", png(100, 40, (200, 30, 30))
        elif self.path == "/green.png":
            kind, body = "image/png", png(3000, 600, (30, 160, 60))
        elif self.path == "/short":                  # it promises more than it sends
            body, extra = b"<title>Short</title>", {"Content-Length": "5000"}
        self.send_response(302 if self.path == "/sent%20on" else 200)
        if self.path == "/sent%20on":
            extra = {"Location": "/deep/../second"}
        if self.path == "/second":                   # in parts, and not in UTF-8
            self.send_header("Content-Type", "text/html; charset=ISO-8859-1")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for part in (b"<title>Sec", b"ond \xe9t\xe9</title><p>", b"x" * 5000, b""):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            return
        self.send_header("Content-Type", kind)
        for name, value in extra.items():
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *_):
        pass


def test_browser(args):
    """The web browser, with a web server of our own on this machine."""
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Site)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    host = "10.0.2.2:%d" % server.server_port        # QEMU's name for this machine
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (browser test)", False, m)
            return
        check("guest can log in (browser test)", m.log_in("guest"), m)
        screen = (1280, 800)

        def paths():
            return [path for path, _ in Site.asked]

        def go(address):
            m.control("l")
            m.keys(address + "\n")

        def colour(x, y, wanted):                    # wait for it
            for _ in range(20):
                if m.screen_pixel(x, y) == wanted:
                    return True
                time.sleep(0.3)
            return False

        m.launch("web")
        at = m.window("Web Browser", 8)
        check("the browser opens", at is not None, m)
        if at is None:
            return
        x, y = at[0] + 3 + 8 + 2 + 16, at[1] + TITLE + 44 + 2 + 16      # where a page's text starts
        time.sleep(0.5)
        m.keys(host + "\n")
        check("it shows a page from a web server", m.window("First", 15) is not None, m)
        check("with its pictures", colour(x + 50, y + 50, (200, 30, 30)), m)
        head = Site.asked[0][1]
        check("and says no more about itself than it must",
              sorted(head) == ["Accept", "Connection", "Host", "User-Agent"] and head["User-Agent"] == "inos", m)
        for _ in range(30):
            if "/green.png" in paths():
                break
            time.sleep(0.2)
        time.sleep(1)
        m.key("end")
        bottom = y - 18 + at[3] - 44 - 26 - 60
        check("End goes to the end, where a wide picture was made to fit", colour(x + 20, bottom, (30, 160, 60)) and
              m.screen_pixel(x + 820, bottom) != (30, 160, 60), m)
        m.key("home")
        check("Home back to the start", colour(x + 50, y + 50, (200, 30, 30)), m)
        m.pointer(x + 30, y + 8, screen, True)
        m.pointer(x + 30, y + 8, screen, False)
        check("a click on a link opens it", m.window("Second \u00e9t\u00e9", 15) is not None and
              paths()[-2:] == ["/sent%20on", "/second"], m)
        m.key("backspace")
        check("Backspace goes back", m.window("First", 15) is not None, m)
        go(host + "/files")
        check("another address can be typed", m.window("Files", 15) is not None, m)
        m.pointer(x + 30, y + 8, screen, True)
        m.pointer(x + 30, y + 8, screen, False)
        check("a page on the web may not open files", m.window("Not shown", 10) is not None, m)
        go(host + "/short")
        time.sleep(2)
        check("a page that did not arrive in full is not shown", "/short" in paths() and m.window("Not shown", 10) is not None, m)
        m.command("start app open /www/index.html", "Started app")
        check("a page on the disk opens in the browser", m.window("Hello from myos", 10) is not None, m)
        check("and the browsers still run", m.command("ps", "browser") and "crashed" not in m.out.decode(errors="replace"), m)
    finally:
        m.stop()
        server.shutdown()


class Certificates:
    """A certificate authority of our own, and what it signs, made with openssl."""
    CONFIG = """
[ca]
default_ca = ours
[ours]
new_certs_dir = .
database = index
rand_serial = yes
default_md = sha256
policy = any
unique_subject = no
copy_extensions = none
[any]
commonName = supplied
[req]
distinguished_name = name
[name]
"""

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="inos-ca.")
        with open(self.path("config"), "w") as f:
            f.write(self.CONFIG)
        open(self.path("index"), "w").close()
        self.make("root", None, "CA:TRUE")
        self.make("middle", "root", "CA:TRUE,pathlen:0")
        self.make("stranger", None, "CA:TRUE")

    def path(self, name):
        return os.path.join(self.dir, name)

    def openssl(self, *words):
        subprocess.run(["openssl"] + list(words), cwd=self.dir, check=True, capture_output=True)

    def make(self, name, signer, constraints="CA:FALSE", names="IP:10.0.2.2,DNS:localhost", key="ec", start=-5, end=30):
        """NAME.key and NAME.pem; the days it is good are counted from today."""
        kind = ["ec", "-pkeyopt", "ec_paramgen_curve:P-256"] if key == "ec" else ["rsa", "-pkeyopt", "rsa_keygen_bits:%s" % key]
        self.openssl("genpkey", "-quiet", "-algorithm", *kind, "-out", name + ".key")
        self.openssl("req", "-new", "-config", "config", "-key", name + ".key", "-subj", "/CN=inos test " + name, "-out", name + ".csr")
        with open(self.path("extensions"), "w") as f:
            f.write("basicConstraints=critical,%s\n" % constraints)
            f.write("keyUsage=keyCertSign\n" if "TRUE" in constraints else "subjectAltName=%s\n" % names)
        day = [time.strftime("%Y%m%d%H%M%SZ", time.gmtime(time.time() + 86400 * d)) for d in (start, end)]
        by = ["-selfsign", "-keyfile", name + ".key"] if signer is None else ["-cert", signer + ".pem", "-keyfile", signer + ".key"]
        self.openssl("ca", "-batch", "-notext", "-config", "config", "-extfile", "extensions", "-startdate", day[0], "-enddate", day[1],
                     *by, "-in", name + ".csr", "-out", name + ".pem")

    def context(self, name, chain=()):
        """What a server with this certificate needs. `chain`: those it sends along."""
        with open(self.path(name + ".chain"), "w") as out:
            for part in (name,) + tuple(chain):
                with open(self.path(part + ".pem")) as f:
                    out.write(f.read())
        c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        c.set_ciphers("DEFAULT:@SECLEVEL=0")            # so that it also does what inos must refuse
        c.load_cert_chain(self.path(name + ".chain"), self.path(name + ".key"))
        return c


class SafeSite(Site):
    """The same pages, and some of their own."""
    asked = []
    PAGES = dict({path: page + "\n" for path, page in Site.PAGES.items()}, **{"/long": "<title>Long</title>" + "0123456789" * 30000 + "\n",
                                "/cut": "<title>Cut</title>only the start of it"})

    def do_GET(self):
        if self.path.startswith("/packages/"):          # a catalogue of apps
            with open(os.path.join("build/catalogue", os.path.basename(self.path)), "rb") as f:
                body = f.read()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()
        if self.path == "/cut":                         # with no length, and no goodbye: somebody cut the line
            self.wfile.flush()
            self.connection = self.connection.detach()
            socket.socket(fileno=self.connection).close()


class QuietServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def shutdown_request(self, request):
        """Python closes a TLS connection without the goodbye that says "that was all"."""
        try:
            request.settimeout(5)
            request.unwrap()
        except (AttributeError, OSError, ValueError):   # plain http, or it is gone
            pass
        super().shutdown_request(request)

    def handle_error(self, *_):
        pass


def serve(site, context=None):
    """Start a web server; with `context`, one that speaks TLS. Returns its port."""
    server = QuietServer(("127.0.0.1", 0), site)
    if context:
        server.socket = context.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server.server_port


def spoiler(port):
    """Between inos and a server: it changes one byte of a long answer."""
    listener = socket.create_server(("127.0.0.1", 0))

    def pass_on(source, to, spoil):
        passed = 0
        try:
            while data := bytearray(source.recv(4096)):
                if spoil and passed < 100000 <= passed + len(data):
                    data[100000 - passed] ^= 1
                passed += len(data)
                to.sendall(data)
            to.shutdown(socket.SHUT_WR)
        except OSError:
            pass

    def work():
        while True:
            client, _ = listener.accept()
            server = socket.create_connection(("127.0.0.1", port))
            threading.Thread(target=pass_on, args=(client, server, False), daemon=True).start()
            threading.Thread(target=pass_on, args=(server, client, True), daemon=True).start()

    threading.Thread(target=work, daemon=True).start()
    return listener.getsockname()[1]


def test_https(args):
    """https with real servers: good ones, and all kinds that must be refused."""
    ca = Certificates()
    ca.make("good", "root")
    ca.make("rsa", "middle", key="2048")
    ca.make("othername", "root", names="DNS:example.org,DNS:*.localhost")
    ca.make("expired", "root", start=-30, end=-1)
    ca.make("early", "root", start=2, end=30)
    ca.make("forged", "stranger")
    ca.make("alone", None)
    ca.make("notca", "good")                            # signed by one that may not sign
    ca.make("weak", "root", key="1024")
    new, old, ancient = ca.context("good"), ca.context("rsa", ["middle"]), ca.context("good")
    new.minimum_version = ssl.TLSVersion.TLSv1_3
    old.maximum_version = ssl.TLSVersion.TLSv1_2
    ancient.minimum_version = ssl.TLSVersion.TLSv1
    ancient.maximum_version = ssl.TLSVersion.TLSv1_1
    plain = serve(SafeSite)
    port = serve(SafeSite, new)
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (https test)", False, m)
            return
        check("random numbers are strong", m.command("random", "Random numbers: strong"), m)

        def get(at, path="/files", host="10.0.2.2", rest=""):
            start = len(m.out)
            m.command("run get https://%s:%d%s%s; echo get ended" % (host, at, path, rest), "\nget ended", 40)
            return m.out[start:].decode(errors="replace")

        for name in ("root", "stranger"):
            with open(ca.path(name + ".pem")) as f:
                SafeSite.PAGES["/%s.pem" % name] = f.read()
        check("an authority that is not known is refused", "nobody that this computer trusts" in get(port), m)
        m.command("run get http://10.0.2.2:%d/root.pem /etc/certificates/test.pem" % plain, "saved", 20)
        check("one in /etc/certificates is trusted (TLS 1.3)", "<title>Files</title>" in get(port), m)
        check("TLS 1.2, RSA, and an authority in between", "<title>Files</title>" in get(serve(SafeSite, old)), m)
        ciphers = []
        for cipher in ("ECDHE-ECDSA-CHACHA20-POLY1305", "ECDHE-ECDSA-AES128-GCM-SHA256", "ECDHE-ECDSA-AES256-GCM-SHA384"):
            c = ca.context("good")
            c.maximum_version = ssl.TLSVersion.TLSv1_2
            c.set_ciphers(cipher)
            ciphers.append("<title>Files</title>" in get(serve(SafeSite, c)))
        check("ChaCha20, AES-128 and AES-256", ciphers == [True] * 3, m)
        check("a long page, whole", get(port, "/long", rest=" /tmp/long").find("saved 300020 bytes") > 0, m)
        for name, why in (("othername", "for another name"), ("expired", "has expired"), ("early", "not good yet"),
                          ("forged", "nobody that this computer trusts"), ("alone", "nobody that this computer trusts"),
                          ("weak", "too easy to forge")):
            check("refused: %s" % name, why in (said := get(serve(SafeSite, ca.context(name)))) and "<title>" not in said, m)
        said = get(serve(SafeSite, ca.context("notca", ["good"])))
        check("refused: signed by one that may not sign", "This may not be" in said and "<title>" not in said, m)
        said = get(serve(SafeSite, ancient))
        check("refused: TLS 1.1", "No secure connection" in said and "<title>" not in said, m)
        check("refused: a server without TLS", "No secure connection" in get(plain), m)
        check("a page that somebody changes on the way does not arrive",
              "did not arrive in full" in get(spoiler(port), "/long", rest=" /tmp/long"), m)
        check("nor one that is cut off", "did not arrive in full" in get(port, "/cut", rest=" /tmp/cut"), m)
        m.command("start tlstest relay 10.0.2.2 %d" % port, "relay on port 443")
        check("a server by its name", "<title>Files</title>" in get(443, host="localhost"), m)
        m.command("echo inos = https://10.0.2.2:%d/packages > /etc/app-sources" % port, "root:")
        check("apps come over https", m.command("run app install mines", "Mines", 40) and
              m.command("ls /apps/mines", "manifest"), m)

        # The browser, with the same servers.
        check("guest can log in (https test)", m.log_in("guest"), m)
        m.launch("web")
        at = m.window("Web Browser", 8)
        check("the browser opens (https test)", at is not None, m)
        if at is None:
            return
        time.sleep(0.5)

        def go(address):
            m.control("l")
            m.keys(address + "\n")

        SafeSite.asked.clear()
        go("https://10.0.2.2:%d" % port)
        check("the browser shows an https page", m.window("First", 20) is not None, m)
        for _ in range(50):
            if len(SafeSite.asked) >= 3:
                break
            time.sleep(0.2)
        check("and fetches its pictures", [p for p, _ in SafeSite.asked][:3] == ["/", "/red.png", "/green.png"], m)
        go("https://10.0.2.2:%d/files" % serve(SafeSite, ca.context("forged")))
        check("but not a page from somebody else", m.window("Not shown", 20) is not None, m)
    finally:
        m.stop()


def test_web_server(args):
    """httpd, asked from outside: QEMU sends a port of this machine to its port 80."""
    with socket.socket() as s:                       # one that is free now
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    m = Machine(args + ["-nic", "user,model=e1000e,hostfwd=tcp:127.0.0.1:%d-:80" % port])
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (web server test)", False, m)
            return
        m.command("service stop session", "root:")
        check("httpd starts", m.command("service start httpd", "on port 80"), m)

        def ask(connection, path, method="GET"):
            connection.request(method, path)
            answer = connection.getresponse()
            return answer.status, answer.read(), answer

        first = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        status, page, answer = ask(first, "/")
        ours = first.sock.getsockname()
        check("a page arrives", status == 200 and b"Hello from" in page and
              answer.getheader("Content-Type").startswith("text/html"), m)
        check("a second one, on the same connection", ask(first, "/style.css")[0] == 200 and first.sock.getsockname() == ours, m)
        check("one that is not there", ask(first, "/nothing")[0] == 404 and ask(first, "/../etc/shadow")[0] == 403, m)
        status, page, answer = ask(first, "/", "HEAD")
        check("HEAD says how long it is, and no more", status == 200 and page == b"" and int(answer.getheader("Content-Length")) > 100, m)

        # Two requests at once, and one in small pieces.
        with socket.create_connection(("127.0.0.1", port), 10) as s:
            s.sendall(b"GET /status HTTP/1.1\r\nHost: x\r\n\r\nGET /style.css HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
            data = b"".join(iter(lambda: s.recv(65536), b""))
        check("two requests in one packet get two answers", data.count(b"HTTP/1.1 200 OK") == 2, m)
        with socket.create_connection(("127.0.0.1", port), 10) as s:
            for part in (b"GET /sta", b"tus HTTP/1.0\r", b"\n\r", b"\n"):
                s.sendall(part)
                time.sleep(0.1)
            data = b"".join(iter(lambda: s.recv(65536), b""))
        check("a request in pieces", data.startswith(b"HTTP/1.1 200 OK") and b"requests served" in data, m)
        with socket.create_connection(("127.0.0.1", port), 10) as s:
            s.sendall(b"nonsense\r\n\r\n")
            data = b"".join(iter(lambda: s.recv(65536), b""))
        check("nonsense gets an error", data.startswith(b"HTTP/1.1 400 "), m)

        # Clients that say nothing must not keep others out.
        silent = [socket.create_connection(("127.0.0.1", port), 10) for _ in range(60)]
        check("60 silent clients do not stop another", ask(http.client.HTTPConnection("127.0.0.1", port, timeout=10), "/")[0] == 200, m)
        for s in silent:
            s.close()
    except (OSError, http.client.HTTPException) as error:
        check("the web server answers (%r)" % error, False, m)
    finally:
        m.stop()


def test_disks_and_network(args):
    """What mount, umount and ping do, in windows: guest unmounts and mounts a
    disk with root's password, and asks the router to answer."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (disks and network test)", False, m)
            return
        check("guest can log in (disks and network test)", m.log_in("guest"), m)
        screen = (1280, 800)

        def click(x, y):
            m.pointer(x, y, screen)
            for down in (True, False):
                m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": "left"}}]})
                time.sleep(0.05)
            time.sleep(0.4)

        # The network cable, which `devices -w` waits for.
        listed = m.qmp_command("human-monitor-command", {"command-line": "info network"})["return"]
        card = re.search(r"(e1000e\.\d+): ", listed).group(1)
        m.command("start devices -w network", "net0")
        for up, word in ((False, "unplugged"), (True, "ready")):
            start = len(m.out)
            m.qmp_command("set_link", {"name": card, "up": up})
            check("a program hears that the cable is " + ("back" if up else "out"),
                  m.read_until("net0     " + word, 10, start), m)

        def mounted(name):                           # and how the table looks
            start = len(m.out)
            m.command("cat /proc/volumes", "mount dev")
            return ("mount %s " % name).encode() in m.out[start:]

        def wait_mounted(name, wanted):
            for _ in range(10):
                if mounted(name) == wanted:
                    return True
                time.sleep(0.5)
            return False

        m.launch("disks")
        at = m.window("Disks", 8)
        check("Disks opens", at is not None, m)
        if at is None:
            return
        time.sleep(0.5)
        x, y = at[0] + 3, at[1] + TITLE
        change = (x + 580 - 12 - 45, y + 480 - 12 - 15)
        start = len(m.out)
        m.command("cat /proc/volumes", "mount dev")
        disks = re.findall(rb"\ndisk (\S+) ", m.out[start:])
        click(*change)
        check("the disk that INOS runs from has no Unmount", m.window("Only root may do this", 1) is None, m)
        click(x + 100, y + 12 + 4 + 13)              # the first; the stick may be further than one can see
        for _ in range(disks.index(b"usb0p1")):
            m.key("down")
        time.sleep(0.4)
        click(*change)
        check("Unmount asks for root's password", m.window("Only root may do this") is not None, m)
        m.keys("wrong\n")
        time.sleep(2.5)
        check("a wrong one does nothing, and it asks again",
              m.window("Only root may do this") is not None and mounted("usb0p1"), m)
        m.keys("root\n")
        check("the right one unmounts the stick", wait_mounted("usb0p1", False), m)
        time.sleep(0.5)
        click(*change)
        m.window("Only root may do this")
        m.keys("root\n")
        check("and mounts it where it was", wait_mounted("usb0p1", True) and
              m.command("cat /mnt/usb0p1/hello.txt", "found on an extra disk"), m)
        time.sleep(0.5)
        click(change[0] - 96, change[1])
        check("Open shows it in Files", m.window("usb0p1", 8) is not None, m)
        m.control("q")

        m.launch("network")
        at = m.window("Network", 8)
        check("Network opens", at is not None, m)
        if at is None:
            return
        time.sleep(0.5)
        x, y = at[0] + 3, at[1] + TITLE

        def marks(count):                            # the colours of the marks in the list
            return [m.screen_pixel(x + 32, y + 236 + 26 * i) for i in range(count)]
        mint = (113, 214, 189)
        click(x + 60, y + 144 + 15)
        time.sleep(3)
        check("the check goes as far as the router", marks(4) == [mint] * 4, m)
        for _ in range(20):                          # the name server takes as long as it takes
            if marks(5)[4] in (mint, (240, 128, 150)):
                break
            time.sleep(0.5)
        time.sleep(4)
        click(x + 548 - 84 - 8 - 42, y + 186 + 15)
        time.sleep(5)
        check("Ping gets four answers from the router", marks(4) == [mint] * 4 and marks(5)[4] != mint, m)
        click(x + 12 + 168 + 60, y + 144 + 15)
        check("a new address needs root's password", m.window("Only root may do this") is not None, m)
        m.keys("root\n")
        check("and then the network is asked for one", m.window("New address", 8) is not None, m)
    finally:
        m.stop()


def snapshot(m, name):
    """For people: the screen as a picture, if HWTEST_PICTURES names a folder."""
    folder = os.environ.get("HWTEST_PICTURES")
    if folder:
        m.qmp_command("screendump", {"filename": f"{os.path.abspath(folder)}/{name}.ppm"})


def test_app_manager(args):
    """Applications: install from the catalogue, start, play, and remove."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (app manager test)", False, m)
            return
        check("guest can log in (app manager test)", m.log_in("guest"), m)
        screen = (1280, 800)

        def click(x, y, button="left"):
            m.pointer(x, y, screen)
            for down in (True, False):
                m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": button}}]})
                time.sleep(0.05)
            time.sleep(0.6)

        def has_mines():
            start = len(m.out)
            m.command("ls /home/guest/.apps", "root:")
            m.read_until("\nroot:", 5, start + 20)
            return b"mines/" in m.out[start:]

        m.launch("applic")
        at = m.window("Applications", 8)
        check("Applications opens", at is not None, m)
        if at is None:
            return
        time.sleep(1)
        x, y, w, h = at[0] + 3, at[1] + TITLE, at[2], at[3]
        installed, catalogue, first, change = (x + 80, y + 29), (x + 80, y + 59), (x + 300, y + 27), (x + w - 50, y + h - 24)
        click(*first)
        click(*change)
        check("guest cannot remove what is everyone's", m.window("Remove an app", 1) is None, m)
        click(*catalogue)
        time.sleep(1)
        click(*first)
        click(*change)
        check("Install asks first", m.window("Install an app") is not None and not has_mines(), m)
        m.key("tab")
        m.key("ret")
        time.sleep(2)
        check("and then installs it, for this user", has_mines(), m)
        click(x + w - 140, y + h - 24)
        at = m.window("Mines", 8)
        check("Open starts it", at is not None, m)
        if at is not None:
            time.sleep(0.7)
            cell = (at[0] + 3 + 12 + 30 * 5 + 15, at[1] + TITLE + 44 + 30 * 5 + 15)
            m.pointer(5, 700, screen)
            before = m.screen_pixel(cell[0] + 9, cell[1] + 9)
            click(*cell)
            m.pointer(5, 700, screen)
            time.sleep(0.4)
            check("a click opens a field", m.screen_pixel(cell[0] + 9, cell[1] + 9) == (255, 255, 255) != before, m)
            m.combo("alt", "f4")
            time.sleep(0.7)
        click(*installed)
        time.sleep(1)
        # Applications, Calculator, Disks, Files, Image Viewer, Log Viewer, and then Mines.
        click(first[0], first[1] + 6 * 26)
        m.key("delete")
        time.sleep(0.7)
        check("Delete asks before it removes", m.window("Remove an app") is not None, m)
        m.key("tab")
        m.key("ret")
        time.sleep(1.5)
        check("and then it is gone", not has_mines() and m.window("Applications") is not None, m)

        # Two apps for everyone, and a catalogue that has newer ones (tests/make_packages.py).
        def says(command, text):
            start = len(m.out)
            m.command(command, "root:")
            return m.read_until(text, 15, start + len(command))

        m.command("run cp /tests/packages/test.pub /etc/app-keys/test.pub", "root:")
        m.command("save /etc/app-sources test = /tests/packages/v1", "root:")
        check("root installs an app and what it needs", says("run app install testtool", "Installed Testbase 1.9"), m)
        m.command("save /etc/app-sources test = /tests/packages/v2", "root:")
        click(x + 80, y + 89)
        time.sleep(2.5)
        snapshot(m, "updates")
        click(x + 230, y + h - 24)
        check("Update all asks for root's password", m.window("Only root may do this") is not None, m)
        m.keys("root")
        m.key("ret")
        time.sleep(4)
        check("and then both are new", says("run app list", "testbase         1.10") and says("run app list", "testtool         2.0"), m)
        snapshot(m, "updated")
        for command in ("run app remove testtool", "run app remove testbase", "rm /etc/app-keys/test.pub",
                        "save /etc/app-sources inos = /packages", "sync"):         # the next tests have this disk too
            m.command(command, "root:")
    finally:
        m.stop()


def test_settings(args):
    """Quick settings, notifications, the Settings program, and what they
    change: every program shows it at once, and it is saved."""
    m = Machine(args)
    screen = (1280, 800)

    def click(x, y):
        m.pointer(x, y, screen, True)
        m.pointer(x, y, screen, False)
        time.sleep(0.5)

    def frames():
        start = len(m.out)
        m.command("windows stats", "inside one window")
        return int(re.search(r"in all: (\d+) frames", m.out[start:].decode(errors="replace")).group(1))

    def saved(file, line):
        return m.command("cat /home/guest/%s" % file, "\n" + line, 5)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT) or not m.log_in("guest"):
            check("guest logs in (settings test)", False, m)
            return
        m.launch("calc")                                # another program's window, beside Settings
        m.window("Calculator", 8)
        m.command("windows move Calculator 940 60", "root:")
        m.combo("meta_l", "i")
        check("Windows+I opens Settings", m.window("Settings") is not None, m)
        for _ in range(20):                             # it may be there before the dock
            dock = m.panel("dock")
            if dock:
                break
            time.sleep(0.5)
        place = m.window("Settings")
        check("and the dock does not cover it", dock and place and place[1] + place[3] <= dock[1], m)
        if place is None:
            return
        m.command("windows move Settings 40 %d" % place[1], "root:")    # not over the other one
        place = m.window("Settings")
        x, y = place[0] + 3, place[1] + TITLE
        cx, cy, cw, ch = m.window("Calculator")
        beside = (cx + 3 + 5, cy + TITLE + 300)         # its edge, in the window colour
        check("the windows are light", m.screen_pixel(*beside) == FROST, m)
        def section(i):                                 # System, Network, Personalisation, Apps, Accounts, Accessibility
            click(x + 80, y + 128 + 30 * i + 15)

        def card(i, right=None):                        # in the middle, or so far from its right edge
            click(x + (840 - right if right else 500), y + 60 + 68 * i + 31)
        section(2)
        card(1)                                         # Colours
        card(0, 60)                                     # the drop-down: Light, Dark
        click(x + 840 - 60, y + 60 + 47 + 2 + 18 + 9)
        dark = (24, 34, 54)
        check("Dark makes it dark, and other programs' windows too",
              m.screen_pixel(x + 600, y + 540) == dark and m.screen_pixel(*beside) == dark, m)
        check("and is saved", saved(".theme", "base = dark"), m)
        card(1, 14 + 28 * 3 + 10 * 2 - 14)              # Mint
        check("the accent is another colour", m.screen_pixel(1135, 8) == (79, 191, 159), m)

        sky = (20, 100)
        section(2)
        card(0)                                         # Background: Changes, Aurora, Day, Night
        click(x + 400, y + 94 + 2 * 26 + 13)            # Day: the one for the time of day may be Night already
        before = m.screen_pixel(*sky)
        click(x + 400, y + 94 + 3 * 26 + 13)            # Night
        night = m.screen_pixel(*sky)
        check("another wallpaper", night != before and sum(night) < 160, m)

        m.combo("meta_l", "a")
        time.sleep(0.6)
        quick = m.panel("quick")
        check("Windows+A opens quick settings", quick is not None, m)
        m.keys("x")                                     # nothing that a window should get
        m.key("esc")
        time.sleep(0.5)
        check("and Esc closes them", m.panel("quick") is None, m)
        click(1250, 14)
        quick = m.panel("quick")
        check("so does the button on the bar", quick is not None, m)
        click(quick[0] + 60, quick[1] + 40)
        check("light again, from there", m.screen_pixel(x + 242, y + 540) == FROST and saved(".theme", "base = light"), m)
        click(quick[0] + 42 + 121, quick[1] + 99)       # the middle of the volume
        check("the volume is a slider", saved(".desktop", "volume = 50") and m.command("sound", "volume 50"), m)
        click(600, 100)
        check("a click elsewhere closes them", m.panel("quick") is None, m)

        def send_one():
            section(0)
            card(1)                                     # Notifications
            card(1, 60)
        send_one()
        toast = m.panel("toast")
        check("a notification pops up", toast is not None and toast[1] == 36, m)
        time.sleep(6.5)
        check("and goes by itself", m.panel("toast") is None, m)
        click(1250, 14)
        taller = m.panel("quick")
        check("quick settings keep it", taller is not None and taller[3] > quick[3], m)
        click(quick[0] + 180, quick[1] + 40)            # Quiet
        check("Quiet is saved", saved(".desktop", "quiet = on"), m)
        click(quick[0] + 300, quick[1] + 159)           # Clear
        cleared = m.panel("quick")
        check("Clear forgets them", cleared is not None and cleared[3] == quick[3], m)
        m.key("esc")
        send_one()
        check("while it is quiet nothing pops up", m.panel("toast") is None, m)

        def moves():
            """Frames drawn while a window goes and comes back."""
            before = frames()
            m.command("windows minimise Calculator", "root:")
            time.sleep(0.5)
            m.command("windows raise Calculator", "root:")
            time.sleep(0.5)
            return frames() - before
        fading = moves()
        click(1250, 14)
        click(quick[0] + 290, quick[1] + 40)            # Animations
        m.key("esc")
        time.sleep(0.5)
        plain = moves()
        check("windows fade, unless animations are off", fading >= plain + 5, m)

        m.command("kill %s" % m.process("quick"), "root:")
        time.sleep(1)
        click(1250, 14)
        check("quick settings start again when they end", m.panel("quick") is not None, m)
    finally:
        m.stop()


def test_session(args):
    """init and the session manager: crashes, logging out, restarting."""
    m = Machine(args)

    def console_shows():
        return m.screen_pixel(1277, 797) == (30, 58, 138)

    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (session test)", False, m)
            return
        check("init runs the session manager", m.command("service", "session    desktop  running"), m)
        m.command("kill %s" % m.process("greeter"), "root:")
        time.sleep(2)
        check("a killed login screen comes back", m.process("greeter") is not None, m)
        check("guest logs in", m.log_in("guest"), m)
        m.command("ps -l", "root:")

        for name in ("topbar", "dock", "launcher"):
            old = m.wait_process(name)                  # the desktop may still be starting it
            m.command("kill %s" % old, "root:")
            check("a killed %s starts again" % name, old is not None and m.wait_process(name, old) is not None, m)
        check("and is there", m.panel("bar") is not None and m.panel("dock") is not None, m)

        # The desktop is a program: if it dies, it starts again.
        old = m.process("desktop")
        m.command("kill %s" % old, "the desktop crashed")
        check("a killed desktop starts again, with its panels", m.desktop_shows(), m)
        check("as a new process", m.process("desktop") not in (None, old), m)
        check("and the same user's", m.window("Log in", 1) is None, m)
        for _ in range(2):
            m.command("kill %s" % m.process("desktop"), "the desktop crashed")
            time.sleep(2.5)
        check("one that keeps crashing ends in the login screen", m.window("Log in", 10) is not None, m)

        # A program that somebody left running cannot open a window there.
        check("a login screen that keeps crashing: not after two", all([
            m.command("kill %s" % m.process("greeter"), "the login screen crashed") and time.sleep(2.5) is None
            for _ in range(2)]) and m.window("Log in", 10) is not None, m)
        m.command("run su -c clock guest", "root:")
        time.sleep(1)
        check("where another user's program gets no window", m.window("Clock", 1) is None, m)
        check("root logs in", m.log_in("root"), m)
        m.launch("clock")
        check("and opens a program", m.window("Clock", 8) is not None, m)
        m.launch("log o")
        check("Log out goes back to the login screen", m.window("Log in", 10) is not None, m)
        check("and the programs have ended", m.process("clock") is None, m)

        old = m.process("session")
        m.command("kill %s" % old, "starting it again")
        time.sleep(4)
        check("init starts a killed session manager again",
              m.process("session") not in (None, old) and m.window("Log in", 10) is not None, m)
        check("root logs in again", m.log_in("root"), m)
        m.launch("text con")
        time.sleep(2)
        check("the launcher has no text console outside recovery mode",
              not console_shows() and m.command("service", "session    desktop  running"), m)
        m.key("esc")
        m.command("service stop session", "root:")
        time.sleep(1)
        check("stopping the session gives the console back", console_shows(), m)
        check("and init does not start it again", m.command("service", "session    desktop  stopped"), m)
        m.command("desktop", "root:")
        check("until somebody asks", m.window("Log in", 10) is not None, m)
        m.command("kill %s" % m.process("init"), "ended by signal 9")
        time.sleep(4)
        check("without init the text console comes back", console_shows() and m.process("session") is None, m)
        check("and the machine still switches off", m.command("shutdown", "Switching off.") and m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_sleep(args):
    """The machine sleeps from the launcher, by a command and from the kernel's
    shell; a key, a mouse button, the power button and the serial port wake it, and
    do nothing else. Nothing is typed on the serial port meanwhile: that wakes it."""
    m = Machine(args)
    try:
        if not m.read_until("Login screen started.", BOOT_TIMEOUT):
            check("the login screen starts (sleep test)", False, m)
            return
        m.read_until("Type help and press Enter.")
        time.sleep(1)
        start = len(m.out)
        m.command("gfx info", "Caching")
        size = re.search(r"Screen: (\d+)x(\d+)", m.out[start:].decode(errors="replace"))
        screen = (int(size.group(1)), int(size.group(2)))
        check("guest logs in (sleep test)", m.log_in("guest"), m)

        def black():
            rows = m.screen_part(0, 0, *screen)
            return not any(any(row) for row in rows)

        def falls_asleep():
            for _ in range(50):
                if black():
                    time.sleep(1)                    # and stays so: the click or key that did it is over
                    return black()
                time.sleep(0.1)
            return False

        def wakes(start, why):
            return m.read_until("until %s." % why, 10, start) and not black()

        m.launch("terminal")
        check("a terminal opens (sleep test)", m.window("Terminal", 10) is not None, m)
        m.key("meta_l")
        time.sleep(0.5)
        x, y, w, h = m.panel("launcher")
        start = len(m.out)
        for down in (True, False):
            m.pointer(x + 60, y + h - 40 - 34 * 3 + 16, screen, down)
        check("Sleep in the launcher: the screen goes black", falls_asleep(), m)
        m.key("x")
        check("a key wakes the machine, and the picture is back", wakes(start, "a key was pressed"), m)
        check("the launcher is closed then", m.panel("launcher") is None, m)
        m.keys("mkdir /tmp/awake\n")
        time.sleep(1)
        check("that key was not typed, and the next ones are", m.command("ls /tmp", "awake"), m)

        start = len(m.out)
        m.launch("sleep")
        check("the launcher's search finds Sleep too", falls_asleep(), m)
        for down in (True, False):
            m.pointer(30, 14, screen, down)
        check("a mouse button wakes it", wakes(start, "a mouse button was pressed"), m)
        time.sleep(0.5)
        check("and is no click", m.panel("launcher") is None, m)

        start = len(m.out)
        m.type("run shutdown -s\r")
        check("shutdown -s lets it sleep", falls_asleep(), m)
        m.qmp_command("system_powerdown")
        check("the power button wakes it", wakes(start, "the power button was pressed"), m)
        m.settle()
        check("and does not switch it off", m.command("echo still on", "\nstill on"), m)

        start = len(m.out)
        m.type("suspend\r")
        check("so does suspend in the kernel's shell", falls_asleep(), m)
        m.type("z")
        check("the serial port wakes it", wakes(start, "something came on the serial port"), m)
        m.settle()
        check("what came is not typed", m.command("echo right", "\nright"), m)
        check("the desktop goes on", m.window("Terminal") is not None and m.desktop_shows(), m)
        check("and so does the network", m.command("ping 10.0.2.2", "time"), m)
        m.qmp_command("system_powerdown")
        check("awake, the power button switches it off again", m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_restart(args):
    """Restart in the launcher closes everything first."""
    m = Machine(args + ["-no-shutdown"])
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT) or not m.log_in("guest"):
            check("guest logs in (restart test)", False, m)
            return
        m.key("meta_l")
        time.sleep(0.3)
        m.keys("restart")
        time.sleep(0.3)
        m.qmp_command("input-send-event", {"events": [      # no letting go: the machine may be off by then
            {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": "ret"}}}]})
        check("Restart in the launcher ends the services", m.read_until("init: ending every service", 15), m)
        # With -no-reboot and -no-shutdown, QEMU stops when the machine resets,
        # and the last picture stays.
        def status():
            return m.qmp_command("query-status").get("return", {}).get("status")
        deadline = time.time() + 20
        while status() != "shutdown" and time.time() < deadline:
            time.sleep(0.2)
        check("and restarts the machine", status() == "shutdown", m)
        check("with a picture on the screen, not the kernel's messages",
              m.screen_pixel(1277, 797) == MIDNIGHT and m.screen_pixel(16, 22) == MIDNIGHT, m)
    finally:
        m.stop()


def test_recovery(args):
    """The boot menu's second entry: a shell on the screen, without the desktop."""
    m = Machine(args)

    def console_shows():
        return m.screen_pixel(1277, 797) == (30, 58, 138)

    try:
        time.sleep(1.5)
        m.key("spc")                                 # the menu shows only when a key is pressed
        time.sleep(0.5)
        m.key("down")
        m.key("ret")
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to recovery mode", False, m)
            return
        check("the boot menu has a recovery mode", b"Recovery mode: root's shell" in m.out, m)
        check("which shows the messages, not the desktop", console_shows() and m.process("session") is None, m)
        check("the kernel says how it was booted", m.command("cat /proc/cmdline", "recovery"), m)
        m.command("desktop", "root:")
        check("the desktop can be started from there", m.window("Log in", 10) is not None, m)
        check("root logs in (recovery test)", m.log_in("root"), m)
        m.launch("text con")
        time.sleep(3)
        check("and Text console in root's launcher goes back", console_shows(), m)
        check("without starting the desktop again", m.command("service", "session    desktop  done"), m)
        check("a machine in recovery mode switches off",
              m.command("shutdown", "Switching off.") and m.wait_exit() == 0, m)
    finally:
        m.stop()


def test_icons(args):
    """The icons on the wallpaper: opening, dragging, the menu, the trash."""
    m = Machine(args)
    screen = (1280, 800)

    def button(name, down):
        m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": name}}]})
        time.sleep(0.05)

    def click(x, y, name="left", times=1):
        m.pointer(x, y, screen)
        for _ in range(times):
            button(name, True)
            button(name, False)
        time.sleep(0.6)

    def drag(start, end):
        m.pointer(*start, screen)
        button("left", True)
        for step in range(1, 11):
            m.pointer(start[0] + (end[0] - start[0]) * step // 10, start[1] + (end[1] - start[1]) * step // 10, screen)
        time.sleep(0.3)
        button("left", False)
        time.sleep(0.6)

    def has(folder, name):                          # tried for a while: a copy takes its time
        for _ in range(4):
            start = len(m.out)
            m.type("run ls /home/guest/%s\r" % folder)
            m.read_until("\nroot:", 5, start)
            if re.search(r"\n%s\r?\n" % re.escape(name), m.out[start:].decode(errors="replace")):
                return True
            time.sleep(0.5)
        return False

    def icon(i):                                    # the middle of its picture
        return 6 + 50 + 100 * (i // 7), 28 + 6 + 31 + 100 * (i % 7)

    def menu_line(i):
        # Its shadow is 6 pixels, and there is room at the left for the menu beside it.
        x, y, w, h = m.panel("menu")
        return x + w - 6 - 134, y + 6 + 5 + 30 * i + 9 * (i > 1) + 9 * (i > 3) + 9 * (i > 5) + 15
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT) or not m.log_in("guest"):
            check("guest logs in (icons test)", False, m)
            return
        for name in ("one.txt", "two.txt"):
            m.command("save /home/guest/Desktop/%s this is %s" % (name, name), "root:")
            m.command("run chown guest:guest /home/guest/Desktop/" + name, "root:")
        time.sleep(3)                               # it looks every two seconds
        check("Home, the trash and two files are on the wallpaper", m.panel("icons") == (0, 28, 112, 412), m)
        click(*icon(0), times=2)
        files = m.window("guest", 8)
        check("a double click on Home opens Files there", files is not None, m)
        m.command("windows move guest 130 60", "root:")     # not over the icons
        time.sleep(0.5)
        click(*icon(2), times=2)
        check("and on a text the Text Editor", m.window("one.txt", 8) is not None, m)
        m.command("windows move one.txt 320 100", "root:")
        m.keys("abc")
        time.sleep(0.4)
        check("which has the keys", m.window("* one.txt") is not None, m)
        m.control("s")
        time.sleep(0.4)

        click(*icon(3))                             # it has the keys now, not the editor
        m.keys("xyz")
        m.key("delete")
        time.sleep(0.6)
        check("Delete puts a file in the trash", has(".trash/files", "two.txt") and not has("Desktop", "two.txt"), m)
        check("and no window saw a key", m.window("one.txt", 1) is not None, m)

        # A new folder comes before the files.
        click(1180, 640, "right")
        check("the right button opens a menu", m.panel("menu") is not None, m)
        m.key("esc")
        time.sleep(0.5)
        check("Esc closes it", m.panel("menu") is None, m)
        click(1180, 640, "right")
        new = menu_line(3)
        click(*new)
        click(new[0] - 265, new[1])                 # the first beside it: Folder
        check("New folder makes one", has("Desktop", "New folder"), m)
        m.keys("fresh\n")
        check("and its name is typed there", has("Desktop", "fresh") and not has("Desktop", "New folder"), m)
        click(*icon(3))
        m.key("f2")
        m.keys("uno\n")
        check("F2 renames, and leaves the ending", has("Desktop", "uno.txt"), m)
        name = icon(3)[0], icon(3)[1] + 38
        click(*name)                                # it is chosen already
        time.sleep(0.8)
        m.keys("one")
        click(1180, 640)                            # that ends it too
        check("so does another click on the name", has("Desktop", "one.txt"), m)
        click(*icon(3))
        m.key("f2")
        m.keys("never")
        m.key("esc")
        time.sleep(0.4)
        check("but not with Esc", has("Desktop", "one.txt") and not has("Desktop", "never.txt"), m)
        m.command("run mkdir /home/guest/Desktop/box", "root:")
        m.command("run chown guest:guest /home/guest/Desktop/box", "root:")
        time.sleep(3)
        drag(icon(4), icon(2))
        check("drag a file on a folder: it moves", has("Desktop/box", "one.txt") and not has("Desktop", "one.txt"), m)
        drag(icon(3), icon(1))
        check("and the folder on the trash", has(".trash/files", "fresh") and not has("Desktop", "fresh"), m)

        # From Files and back: Pictures is in the user's home.
        m.command("windows minimise one.txt", "root:")
        m.command("windows raise guest", "root:")
        time.sleep(0.6)
        inside = (130 + 3 + 182 + 60, 60 + TITLE + 150 + 26 * 4 + 13)   # the fifth: after Desktop, Documents, Downloads, Music
        drag(inside, (1180, 640))
        check("drag from a window to the wallpaper", has("Desktop", "Pictures") and not has(".", "Pictures"), m)
        drag(icon(3), (inside[0] + 224, inside[1] + 120))
        check("and from there into the window", has(".", "Pictures") and not has("Desktop", "Pictures"), m)

        click(*icon(2))                             # box: cut here, pasted there, and back
        m.control("x")
        click(130 + 3 + 500, 60 + TITLE + 420)
        m.control("v")
        check("cut on the wallpaper and paste in Files", has(".", "box") and not has("Desktop", "box"), m)
        click(inside[0], 60 + TITLE + 150 + 13)
        m.control("x")
        click(1180, 640)
        m.control("v")
        check("and the other way", has("Desktop", "box") and not has(".", "box"), m)
        time.sleep(2.5)

        click(1180, 640, "right")
        click(*menu_line(0))
        check("the icons can be hidden", m.panel("icons") == (0, 28, 1, 1) and
              m.command("cat /home/guest/.desktop", "\nicons = off", 5), m)
        click(1180, 640, "right")
        click(*menu_line(0))
        check("and shown again", m.panel("icons") == (0, 28, 112, 312), m)
        click(1180, 640, "right")
        click(*menu_line(6))
        check("Change the wallpaper opens Settings", m.window("Settings", 8) is not None, m)
        m.command("kill %s" % m.process("icons"), "root:")
        time.sleep(1.5)
        check("the icons start again when they end", m.panel("icons") == (0, 28, 112, 312), m)
    finally:
        m.stop()


def test_settings_people(args):
    """Settings: the search, Default apps, and people and their passwords."""
    m = Machine(args)
    screen = (1280, 800)

    def click(x, y):
        m.pointer(x, y, screen, True)
        m.pointer(x, y, screen, False)
        time.sleep(0.5)

    def said(line, expect):                             # what a command prints, not its echo
        for _ in range(8):
            m.settle()
            start = len(m.out)
            m.type(line + "\r")
            m.read_until("\nroot:/", 5, start)         # the prompt, not root's line in /etc/passwd
            if expect in m.out[start:].decode(errors="replace").split("\n", 1)[-1]:
                return True
            time.sleep(0.5)
        return False
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT) or not m.log_in("guest"):
            check("guest logs in (people test)", False, m)
            return
        m.combo("meta_l", "i")
        place = m.window("Settings")
        if place is None:
            check("Settings opens (people test)", False, m)
            return
        x, y = place[0] + 3, place[1] + TITLE

        def card(i, right=None):
            click(x + (840 - right if right else 500), y + 60 + 68 * i + 31)

        def search(words):                              # and Enter opens the first that it finds
            click(x + 100, y + 99)
            m.keys(words + "\n")
            time.sleep(0.5)

        # What it leaves to other programs.
        for words, line, title in ("network", 3, "Network"), ("installed", 0, "Applications"), ("storage", None, "Disks"):
            search(words)
            for i in range(6, 0, -1) if line is None else (line,):  # after the disks, however many there are
                card(i)
                if m.window(title, 2) is not None:
                    break
            check("Settings leads to %s" % title, m.window(title) is not None, m)
            m.combo("alt", "f4")
            time.sleep(0.5)

        # Default apps: the browser for .html, and no choice again.
        search("default")
        click(x + 400, y + 128 + 4 + 8 * 26 + 13)       # .html, after Folders, Other text, .bmp .c .conf .css .h .htm
        card(0, 60)
        click(x + 840 - 60, y + 60 + 46 + 2 + 18 + 9)   # after Automatic: Web Browser
        check("a default app is saved", said("cat /home/guest/.defaults", ".html = browser"), m)
        card(0, 60)
        click(x + 840 - 60, y + 60 + 46 + 2 + 9)
        check("and Automatic forgets it", not m.command("cat /home/guest/.defaults", "\n.html =", 2), m)

        # Another password, with a wrong old one first.
        search("your pass")
        card(0, 60)
        check("the search finds the password", m.window("Change your password") is not None, m)
        m.keys("wrong\tsecond\tsecond\n")
        time.sleep(2)
        check("the old password must be right", m.window("Change your password") is not None, m)
        m.keys("guest\n")
        time.sleep(2)
        check("then it is changed", m.window("Change your password", 1) is None, m)

        # A new person: guest needs root's password for it.
        card(1, 60)
        m.keys("ann o neill\tann\tapple\tpear\n")
        time.sleep(0.5)
        check("two different passwords are not taken", m.window("Add a person") is not None, m)
        m.keys("apple\n")
        check("root's password is asked for", m.window("Only root may do this") is not None, m)
        m.keys("root\n")
        check("a person is added", said("cat /etc/passwd", "ann:x:1001:1001:ann o neill:/home/ann:/bin/sh"), m)
        check("with a home of their own", said("run ls -l /home", "ann      ann"), m)

        # They can log in; and guest with the new password.
        m.launch("log o")
        if m.window("Log in", 10) is None:
            check("log out (people test)", False, m)
            return
        check("the new person logs in", m.log_in("ann", "apple"), m)
        m.launch("log o")
        check("the password from Settings works", m.window("Log in", 10) is not None and m.log_in("guest", "second"), m)

        # Remove them again.
        m.combo("meta_l", "i")
        time.sleep(1)
        search("remove people")
        click(x + 400, y + 60 + 2 * 68 + 32 + 4 + 2 * 26 + 13)  # root, guest, ann
        click(x + 840 - 50, y + 580 - 12 - 24)          # Remove...
        check("removing asks first", m.window("Remove a person") is not None, m)
        m.combo("shift", "tab")                         # from Cancel to Keep their files
        m.key("ret")
        time.sleep(0.6)
        m.keys("root\n")
        check("a person is removed", said("run ls -l /home", "ann.old"), m)
        check("and cannot log in", not m.command("cat /etc/passwd", "\nann:", 2), m)

        # The tests after this one use the same disk, and log in as guest.
        m.command("run rm -r -f /home/ann.old", "root:")
        search("your pass")
        card(0, 60)
        m.keys("second\tguest\tguest\n")
        time.sleep(2)
        check("guest's password is as it was", m.window("Change your password", 1) is None, m)
        m.launch("log o")
        check("and works", m.window("Log in", 10) is not None and m.log_in("guest"), m)
    finally:
        m.stop()


def test_apps(args):
    """The file manager and the text editor, as people use them."""
    m = Machine(args)
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            check("boots to the shell (apps test)", False, m)
            return
        check("guest can log in (apps test)", m.log_in("guest"), m)
        screen = (1280, 800)

        def button(name, down):
            m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": name}}]})
            time.sleep(0.05)

        def click(x, y, name="left", times=1):
            m.pointer(x, y, screen)
            for _ in range(times):
                button(name, True)
                button(name, False)
            time.sleep(0.6)

        def says(line, expect):                      # what a command prints, not its echo
            for _ in range(4):
                m.settle()
                start = len(m.out)
                m.type(line + "\r")
                m.read_until("\nroot:", 5, start)
                if expect in m.out[start:].decode(errors="replace").split("\n", 1)[-1]:
                    return True
                time.sleep(0.7)
            return False

        def write(name, text):                       # one of the guest's documents
            m.command("save /home/guest/Documents/%s %s" % (name, text), "root:")
            m.command("run chown guest:guest /home/guest/Documents/" + name, "root:")

        def item(i):                                 # one of the rows
            x, y, w, h = files
            return x + 3 + 182 + 60, y + TITLE + 150 + 26 * i + 13

        # Files, from the dock, at home.
        click(*m.dock_cell(1))
        files = m.window("guest")
        check("the dock opens Files, at home", files is not None, m)
        if files is None:
            return
        time.sleep(0.5)
        click(*item(1), times=2)
        check("a double click goes into a folder", m.window("Documents") == files, m)
        m.control("n")                               # a new folder: its name is asked
        time.sleep(0.7)
        m.keys("work\n")
        check("Ctrl+N makes a folder", says("run ls -l /home/guest/Documents", "work"), m)
        write("a.txt", "first")
        time.sleep(3)                                # it looks every two seconds
        click(*item(1))
        m.control("c")
        time.sleep(0.4)
        click(*item(0), times=2)
        check("Files shows the new file, and goes into the new folder", m.window("work") == files, m)
        m.control("v")
        check("copy and paste", says("cat /home/guest/Documents/work/a.txt", "first"), m)
        m.key("backspace")
        time.sleep(0.7)
        check("Backspace goes up", m.window("Documents") == files, m)

        # Drag the file on the folder: it moves, and the one there is asked about.
        m.command("rm /home/guest/Documents/work/a.txt", "root:")
        time.sleep(0.5)
        fx, fy = item(1)
        tx, ty = item(0)
        m.pointer(fx, fy, screen)
        button("left", True)
        for step in range(1, 11):
            m.pointer(fx + (tx - fx) * step // 10, fy + (ty - fy) * step // 10, screen)
        button("left", False)
        check("drag a file on a folder: it moves", says("cat /home/guest/Documents/work/a.txt", "first") and
              not says("run ls /home/guest/Documents", "a.txt"), m)

        # The trash.
        click(*item(0))
        m.key("delete")
        check("Delete puts it in the trash", says("run ls /home/guest/.trash/files", "work"), m)
        check("and out of the folder", not says("run ls /home/guest/Documents", "work"), m)

        # Open with: once, and always.
        write("a.html", "words")
        time.sleep(3)
        px, py = item(0)
        click(px, py, name="right")
        click(px + 100, py + 64 + 30 + 15)           # under Cut, Copy, Rename and Delete: Open, Open with
        click(px + 265 + 100, py + 94 + 74 + 10)     # beside it: Text Editor, Web Browser, .html: always with...
        click(px + 100, py + 20)                     # where the first menu was: Text Editor
        check("Open with, always: saves the choice", says("cat /home/guest/.defaults", ".html = texteditor"), m)
        check("and opens the page in the Text Editor", m.window("a.html", 8) is not None, m)
        m.combo("alt", "f4")
        time.sleep(0.8)
        click(*item(0), times=2)
        check("as a double click does from then on", m.window("a.html", 8) is not None, m)
        m.combo("alt", "f4")
        m.command("rm /home/guest/Documents/a.html", "root:")
        m.command("rm /home/guest/.defaults", "root:")

        # The text editor: a file opens in it from Files.
        write("b.txt", "one two one")
        time.sleep(3)
        click(*item(0), times=2)
        check("a double click on text opens the Text Editor", m.window("b.txt", 8) is not None, m)
        time.sleep(0.5)
        m.key("end")
        m.keys(" three")
        check("its title tells of changes", m.window("* b.txt") is not None, m)
        m.control("s")
        check("Ctrl+S saves", says("cat /home/guest/Documents/b.txt", "one two one three"), m)
        check("and the title says so", m.window("b.txt") is not None, m)
        m.control("z")
        m.control("s")
        time.sleep(0.5)
        check("Ctrl+Z takes back what was typed", not says("cat /home/guest/Documents/b.txt", "three"), m)
        m.control("f")
        time.sleep(0.4)
        m.keys("one")
        m.key("tab")                                 # Next, Replace by
        m.key("tab")
        m.keys("four")
        m.key("tab")                                 # Replace, All
        m.key("tab")
        m.key("ret")
        time.sleep(0.5)
        m.control("s")
        check("find and replace", says("cat /home/guest/Documents/b.txt", "four two four"), m)
        m.key("esc")
        m.keys("x")
        time.sleep(0.4)
        m.combo("alt", "f4")
        time.sleep(0.8)
        check("closing with changes asks first", m.window("Not saved yet") is not None, m)
        m.key("esc")
        time.sleep(0.5)
        check("Esc keeps the text open", m.window("* b.txt") is not None, m)
        check("the editor may not start programs or use the network", says("run app info texteditor", "Read") and
              not says("run app info texteditor", "etwork"), m)

        # An app that is installed while the desktop runs is in the launcher.
        m.command("run cp -r /apps/texteditor /tmp/notes", "root:")
        m.command("save /tmp/notes/manifest id = org.inos.notes", "root:")
        for line in ("name = Notes", "version = 1.0", "program = app.elf", "icon = icon.bmp", "permissions = files"):
            m.command("append /tmp/notes/manifest " + line, "root:")
        check("install an app while the desktop runs", says("run app install --unsigned /tmp/notes", "Installed Notes 1.0"), m)
        m.launch("notes")
        time.sleep(1.5)
        check("the launcher has an app installed just now", m.window("New text", 8) is not None, m)
    finally:
        m.stop()


def test_files(args):
    """The file manager's tabs, address, search, columns, and menus."""
    m = Machine(args)
    screen = (1280, 800)
    home = "/home/guest/Documents"

    def click(x, y, name="left", times=1):
        m.pointer(x, y, screen)
        for _ in range(times):
            for down in (True, False):
                m.qmp_command("input-send-event", {"events": [{"type": "btn", "data": {"down": down, "button": name}}]})
                time.sleep(0.05)
        time.sleep(0.6)

    def drag(start, end):
        m.pointer(*start, screen)
        m.pointer(*start, screen, True)
        for step in range(1, 11):
            m.pointer(start[0] + (end[0] - start[0]) * step // 10, start[1] + (end[1] - start[1]) * step // 10, screen)
        time.sleep(0.3)
        m.pointer(*end, screen, False)
        time.sleep(0.8)

    def says(line, expect):                          # what a command prints, not its echo
        for _ in range(4):
            m.settle()
            start = len(m.out)
            m.type(line + "\r")
            m.read_until("\nroot:", 5, start)
            if expect in m.out[start:].decode(errors="replace").split("\n", 1)[-1]:
                return True
            time.sleep(0.7)
        return False
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT) or not m.log_in("guest"):
            check("guest logs in (files test)", False, m)
            return
        m.command("run rm -r -f %s/b.txt" % home, "root:")      # what the test before this one left
        m.command("run mkdir %s/zoo" % home, "root:")
        for name, text in (("one.txt", "1"), ("two.txt", "the largest of these three"), ("tri.txt", "three"), ("zoo/deep.txt", "far down")):
            m.command("save %s/%s %s" % (home, name, text), "root:")
        for name in ("zoo", "one.txt", "two.txt", "tri.txt", "zoo/deep.txt"):
            m.command("run chown guest:guest %s/%s" % (home, name), "root:")
        click(*m.dock_cell(1))
        files = m.window("guest")
        if files is None:
            check("Files opens (files test)", False, m)
            return
        time.sleep(0.5)
        x, y = files[0] + 3, files[1] + TITLE

        def row(i):
            return x + 182 + 60, y + 150 + 26 * i + 13

        # The address and the tabs.
        click(*row(1), times=2)
        check("a folder opens (files test)", m.window("Documents") == files, m)
        click(x + 210, y + 57)                       # Home, in the address
        check("a name in the address goes there", m.window("guest") == files, m)
        click(x + 480, y + 57)                       # beside the names: now it is text
        m.keys("/icons\n")
        check("an address can be typed", m.window("icons") == files, m)
        m.control("t")
        time.sleep(0.5)
        click(x + 6 + 2 * 190 + 17, y + 20)          # the plus after two tabs
        check("the plus opens a tab at home", m.window("guest") == files, m)
        click(*row(1), times=2)
        m.combo("ctrl", "tab")
        check("each tab has its own folder", m.window("icons") == files, m)
        click(x + 6 + 2 * 190 + 60, y + 20)
        check("a click chooses a tab", m.window("Documents") == files, m)
        click(x + 6 + 190 - 14, y + 20)              # the first one's cross
        m.combo("ctrl", "tab")
        check("the cross closes a tab, and the others stay", m.window("icons") == files, m)
        m.control("w")
        check("so does Ctrl+W", m.window("Documents") == files, m)

        # The columns: zoo is first, being a folder, and then the largest.
        size = x + 920 - 8 - 60
        click(size, y + 132)
        click(*row(1), times=2)
        check("a click on Size puts the largest first", m.window("two.txt", 8) is not None, m)
        m.combo("alt", "f4")
        time.sleep(0.6)
        click(size, y + 132)
        click(*row(1), times=2)
        check("and again, the smallest", m.window("one.txt", 8) is not None, m)
        m.combo("alt", "f4")
        time.sleep(0.6)
        click(x + 250, y + 132)

        # The search looks into folders too.
        m.control("f")
        m.keys("deep")
        time.sleep(1.5)
        click(*row(0), times=2)
        check("the search finds what is in a folder there", m.window("deep.txt", 8) is not None, m)
        m.combo("alt", "f4")
        time.sleep(0.6)
        click(*row(0))
        m.control("r")
        time.sleep(0.6)
        m.control("a")
        m.keys("found.txt\n")
        check("and it is renamed where it is", says("run ls %s/zoo" % home, "found.txt"), m)
        m.control("f")
        m.key("esc")
        time.sleep(0.8)

        # The menu: with the mouse, and with the keys.
        px, py = row(2)                              # zoo, one.txt, tri.txt, two.txt
        click(px, py, "right")
        click(px + 4 + 64 * 3 + 32, py + 30)         # Delete, the last of the four at its top
        check("Delete at the top of the menu", says("run ls /home/guest/.trash/files", "tri.txt") and
              not says("run ls " + home, "tri.txt"), m)
        click(x + 400, y + 400, "right")
        for _ in range(5):                           # View, Sort by, Refresh, Paste, New
            m.key("down")
        m.key("right")                               # Folder
        m.key("ret")
        time.sleep(0.7)
        m.keys("made\n")
        check("the arrow keys go through a menu and the one beside it", says("run ls " + home, "made"), m)
        click(x + 400, y + 400, "right")
        m.key("esc")
        m.key("backspace")
        check("Esc closes the menu, and then the keys work again", m.window("guest") == files, m)

        # How it looks is remembered: the button at the lower right, and back.
        click(x + 920 - 8 - 16, y + 560 - 14)
        check("large icons are remembered", says("cat /home/guest/.settings/filemanager", "view = icons"), m)
        click(x + 182 + 60 + 112, y + 124 + 40, times=2)
        check("and are there", m.window("Documents") == files, m)
        click(x + 920 - 8 - 46, y + 560 - 14)
        check("and the details again", says("cat /home/guest/.settings/filemanager", "view = details"), m)
        click(x + 920 - 8 - 45, y + 95)
        check("the details pane can be shown", says("cat /home/guest/.settings/filemanager", "pane = on"), m)
        click(x + 920 - 8 - 45, y + 95)
        check("and hidden", says("cat /home/guest/.settings/filemanager", "pane = off"), m)

        # A name is changed where it is.
        click(*row(2))                               # made, zoo, one.txt, two.txt
        m.key("f2")
        m.keys("uno\n")
        check("F2 renames, and leaves the ending", says("run ls " + home, "uno.txt"), m)
        click(*row(3))
        time.sleep(0.8)
        click(*row(3))
        time.sleep(0.8)
        m.keys("one")
        click(*row(0))
        check("so does another click on the name, until one beside it", says("run ls " + home, "one.txt"), m)
        m.key("f2")
        m.keys("zoo\n")
        time.sleep(0.6)
        m.key("ret")                                 # the message
        time.sleep(0.4)
        m.key("esc")
        check("a name that is taken is not", says("run ls " + home, "made"), m)

        # A tab to a window of its own, and back.
        click(x + 6 + 190 + 17, y + 20)
        drag((x + 6 + 190 + 60, y + 20), (1240, 90))
        other = m.window("guest", 8)
        check("a tab let go on the wallpaper gets a window", other is not None and other != files and
              m.window("Documents") == files, m)
        if other:
            time.sleep(0.5)
            drag((other[0] + 3 + 60, other[1] + TITLE + 20), (x + 20, y + 20))
            check("and becomes the first tab of another", m.window("guest") == files and m.window("Documents", 1) is None, m)
            m.combo("ctrl", "tab")
            check("whose own is still there", m.window("Documents") == files, m)
            drag((x + 6 + 190 + 60, y + 20), (x + 20, y + 20))
            m.control("w")                           # the one that shows, now the first
            check("tabs can change places", m.window("guest") == files, m)
        for name in ("zoo", "made", "one.txt", "two.txt"):      # the next test has the same disk
            m.command("run rm -r -f %s/%s" % (home, name), "root:")
        m.control("w")
        time.sleep(0.6)
        check("closing the last tab closes the window", m.window("Documents", 1) is None, m)
    finally:
        m.stop()


def main():
    args = sys.argv[1:]
    test_serial_and_power_button(args)
    test_pipelines(args)
    test_boot_to_desktop(args)
    test_user_display_server(args)
    test_graphics_card(args)
    test_acpi_reset(args)
    test_desktop(args)
    test_terminal(args)
    test_widgets(args)
    test_windows(args)
    test_drag(args)
    test_apps(args)
    test_files(args)
    test_small_apps(args)
    test_logs(args)
    test_disks_and_network(args)
    test_icons(args)
    test_app_manager(args)
    test_browser(args)
    test_https(args)
    test_web_server(args)
    test_settings(args)
    test_settings_people(args)
    test_session(args)
    test_sleep(args)
    test_restart(args)
    test_recovery(args)
    passed = sum(results)
    print("hwtest: %d passed, %d failed" % (passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
