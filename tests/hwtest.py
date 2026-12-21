#!/usr/bin/env python3
"""Hardware tests that need the host's help (make test runs them after
the self-test): typing on the serial port, typing on the USB keyboard
and moving the USB mouse, pressing the ACPI power button, resetting
through the ACPI reset register.

    tests/hwtest.py QEMU-ARGUMENTS...

Each test boots QEMU with the given arguments (myos.iso, not the
self-test image), plus a serial port on our stdin/stdout and a QMP
socket for "pressing buttons", then talks to the shell over the serial
port. Python's standard library only."""
import json, os, re, select, socket, subprocess, sys, tempfile, time

BOOT_TIMEOUT = 90
STEP_TIMEOUT = 30


class Machine:
    def __init__(self, args):
        self.dir = tempfile.mkdtemp(prefix="inos-hw.")
        self.qmp_path = os.path.join(self.dir, "qmp.sock")
        self.proc = subprocess.Popen(
            ["qemu-system-x86_64"] + args +
            ["-serial", "stdio", "-display", "none", "-qmp", "unix:" + self.qmp_path + ",server,nowait"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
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

    def command(self, line, expect, timeout=STEP_TIMEOUT):
        start = len(self.out)
        self.type(line + "\r")
        return self.read_until(expect, timeout, start)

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
    print("hwtest: %s %s" % ("ok    " if ok else "FAILED", name), flush=True)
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


def main():
    args = sys.argv[1:]
    test_serial_and_power_button(args)
    test_acpi_reset(args)
    passed = sum(results)
    print("hwtest: %d passed, %d failed" % (passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()
