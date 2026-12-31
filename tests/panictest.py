#!/usr/bin/env python3
"""Kernel panics (make panictest). Each one gets a machine of its own, breaks its
kernel with the shell's panic command (kernel/debug/panic_test.c), and reads the report
on the serial port. Then the bugs that end only one thread, which leave a stack
trace too, and what a panic does to the self-test.

    tests/panictest.py DIRECTORY MKE2FS CPU

DIRECTORY gets the logs, panic-KIND.log. Python's standard library only."""
import concurrent.futures, os, re, shutil, subprocess, sys

sys.dont_write_bytecode = True
from hwtest import BOOT_TIMEOUT, Machine

FOLDER, MKE2FS, CPU = sys.argv[1], sys.argv[2], sys.argv[3].split()
AT_ONCE = max(1, (os.cpu_count() or 1) // 2)
PANIC_SCREEN = (16, 24, 39)                          # console.c

# What the report must say, besides what every one has.
AT = r"0x[0-9a-f]{16}  "
KINDS = {
    "call": [r"Reason: +a test, number 42", AT + r"panic_test\+0x\w+\n" + "  " + AT + r"cmd_panic\+"],
    "read": [r"the kernel read 0xffffd80000000000, which is not mapped", AT + r"panic_test\+"],
    "write": [r"the kernel wrote to 0x0{15}8, which is not mapped", r"CR2 0{15}8 ", AT + r"panic_test\+"],
    "jump": [r"the kernel ran code at 0x0{16}, which is", r"  0x0{16}\n  " + AT + r"panic_test\+"],
    "stack": [r"Kernel stack overflow", r"Thread: +\d+ \(deep\)", AT + r"fill_stack\+\w+  \(and \d+ more times\)\n  " + AT + "thread_entry"],
    "smash": [r"stack smashing detected", r"Thread: +\d+ \(smash\)", AT + r"smash\+"],
    "printing": [r"the kernel read 0xffffd80000000000", AT + r"print_format\+\w+\n  (" + AT + r"kvprint\+\w+\n  )?" + AT + r"kprintf\+"],
    "gs": [r"GS: +was broken \(0x0{12}1000\)", AT + r"panic_test\+"],
    # Each other CPU panics too, or is stopped just before it does or as it begins to
    # (its two lines are then begin and panic): all are right.
    "all": [r"(?s)(CPU \d: stopped, thread [^\n]*\n(  0x[^\n]*\n)?  " + AT + r"panic(_together)?\+.*){2}",
            AT + r"panic_together\+\w+\n  " + AT + r"smp_call_poll\+"],
    "stuck": [r"CPU \d: stopped, thread \d+ \(stuck\)\n  " + AT + r"spin_thread\+"],
    "module": [r"the kernel wrote to 0xffffd80000000000", AT + r"module faulty, 0x\w+ into its code\n  " + AT + "(start_module|module_load)"],
    "report": [r"(?s)(this part of the report failed: Page fault.*){2}", r"Reason: +a test whose report"],
}
OTHER_COMMANDS = {"module": "module load /tests/modules/faulty.ko"}
EVERY = [r"INOS KERNEL PANIC", r"CPU: +\d of 4\n", r"Backtrace \(", r"CPU \d: stopped", r"The last messages before it:\n(.*\n)*.*Type help", r"System halted\."]


def flags(root, image="myos.iso"):
    return ["-M", "q35", "-cpu", *CPU, "-smp", "4", "-m", "256M", "-cdrom", image, "-no-reboot", "-boot", "d",
            "-snapshot", "-device", "piix3-ide,id=piix", "-drive", "id=root,file=%s,format=raw,if=none" % root,
            "-device", "ide-hd,drive=root,bus=piix.0,unit=0"]


def missing(text, patterns):
    return ["it does not say: " + p for p in patterns if not re.search(p, text)]


def one_panic(kind):
    m = Machine(flags("testroot.img"))
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            return ["it did not boot"]
        m.settle()
        start = len(m.out)
        m.type((OTHER_COMMANDS.get(kind) or "panic " + kind) + "\r")
        m.read_until("System halted.", 30, start)
        m.settle()
        text = m.out[start:].decode(errors="replace").replace("\r", "")
        every = [p for p in EVERY if kind != "report" or not p.startswith("CPU: ")]     # that part fails there
        wrong = missing(text, every + KINDS[kind])
        if "did not stop" in text:
            wrong.append("a CPU did not stop")
        if text.count("INOS KERNEL PANIC") != 1:
            wrong.append("there is not exactly one report")
        if m.screen_pixel(1270, 5) != PANIC_SCREEN:
            wrong.append("it is not on the screen")
        if wrong:
            wrong += ["the report was:"] + text.split("\n")
        return wrong
    finally:
        with open(os.path.join(FOLDER, "panic-%s.log" % kind), "wb") as f:
            f.write(m.out)
        m.proc.kill()


def one_thread():
    """Bugs that the kernel survives: the trace names the function, and the shell goes on."""
    m = Machine(flags("testroot.img"))
    try:
        if not m.read_until("Type help and press Enter.", BOOT_TIMEOUT):
            return ["it did not boot"]
        wrong = []
        for command, function in (("overflow", "recurse"), ("smash " + "A" * 40, "greet_thread"), ("watchdog test", "spin_thread")):
            m.settle()
            start = len(m.out)
            m.command(command, "root:")
            m.command("echo still here", "\nstill here")
            text = m.out[start:].decode(errors="replace").replace("\r", "")
            wrong += [command.split()[0] + ": " + w for w in missing(text, [AT + function + r"\+", "\nstill here"])]
        return wrong
    finally:
        with open(os.path.join(FOLDER, "panic-threads.log"), "wb") as f:
            f.write(m.out)
        m.proc.kill()


def selftest():
    """A panic ends the self-test at once, as a failure."""
    root = os.path.join(FOLDER, "panic-root.img")
    script = os.path.join(FOLDER, "panic-selftest.sh")
    shutil.copy("testroot.img", root)
    with open(script, "w") as f:
        f.write("panic call\n")
    debugfs = re.sub("mke2fs$", "debugfs", MKE2FS)
    for request in ("rm /tests/selftest.sh", "write %s /tests/selftest.sh" % script):
        subprocess.run([debugfs, "-w", "-R", request, root], check=True, capture_output=True)
    done = subprocess.run(["tests/run-selftest.sh", os.path.join(FOLDER, "panic-selftest.log"), *flags(root, "test.iso"),
                           "-serial", "stdio", "-display", "none", "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04"],
                          capture_output=True, text=True, env=dict(os.environ, SELFTEST_TIMEOUT=str(BOOT_TIMEOUT)))
    os.remove(root)
    return ([] if done.returncode == 1 else ["exit status %d" % done.returncode]) + \
        missing(done.stdout, [r"Self-test FAILED: the kernel panicked:"])


def main():
    os.makedirs(FOLDER, exist_ok=True)
    tests = {"panic " + k: lambda k=k: one_panic(k) for k in KINDS}
    tests.update({"bugs that end one thread": one_thread, "a panic in the self-test": selftest})
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(AT_ONCE) as pool:
        running = {name: pool.submit(test) for name, test in tests.items()}
        for name, future in running.items():
            wrong = future.result()
            failed += bool(wrong)
            print("panictest: %s: %s" % ("FAILED" if wrong else "ok", name), *wrong, sep="\n    ", flush=True)
    print("panictest: %d passed, %d failed" % (len(tests) - failed, failed))
    return 1 if failed else 0


sys.exit(main())
