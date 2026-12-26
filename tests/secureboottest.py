#!/usr/bin/env python3
"""Secure Boot (docs/secure-boot.md): with it on, secure.iso boots inos, and
nothing that was changed does.

    tests/secureboottest.py WORKDIR KEYS

QEMU runs the real UEFI firmware, OVMF, with our keys enrolled as someone would
in the setup screen of a PC. Each case is a CD image that goes wrong at another
link of the chain, and the log has to show the link that refused it, so that
a machine that hangs for another reason is no success. Needs the packages ovmf,
sbsigntool and python3-virt-firmware."""
import concurrent.futures, os, re, shutil, subprocess, sys, time

WORK, KEYS = sys.argv[1], sys.argv[2]
CODE = "/usr/share/OVMF/OVMF_CODE_4M.secboot.fd"
VARS = "/usr/share/OVMF/OVMF_VARS_4M.fd"
OWNER = "11111111-2222-3333-4444-123456789abc"      # who added the keys: any number will do
TIMEOUT = 150
MODULE = "module: uuid loaded at"
FIRMWARE_NO = "Access Denied"
# Limine writes to the screen, and through the firmware to the serial port.
LIMINE_NO = r"(?i)hash|checksum|blake2b"


def run(*command):
    subprocess.run(command, check=True, stdout=subprocess.DEVNULL)


def path(name):
    return os.path.join(WORK, name)


def firmware(name, *keys):
    """The firmware's settings, with these keys and Secure Boot on."""
    run("virt-fw-vars", "--loglevel", "error", "--input", VARS, "--output", path(name), "--no-microsoft", "--sb",
        "--set-pk", OWNER, keys[0], "--add-kek", OWNER, keys[1], "--add-db", OWNER, keys[2])
    return path(name)


def patched(source, name, old, new):
    """A copy of an image with every `old` replaced by `new`, which is as long."""
    with open(source, "rb") as f:
        data = f.read()
    assert len(old) == len(new) and old in data
    with open(path(name), "wb") as f:
        f.write(data.replace(old, new))
    return path(name)


def boot(name, iso, settings, want, never):
    """Boot until the log matches `want`. What is wrong, or None."""
    mine = path(name + ".vars")
    shutil.copy(settings, mine)
    shutil.copy("root.img", path(name + ".root"))
    log = path(name + ".log")
    with open(log, "wb") as out:
        qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-M", "q35,smm=on", "-cpu", "qemu64,+smep,+smap,+rdrand", "-smp", "1", "-m", "256M",
             "-global", "driver=cfi.pflash01,property=secure,value=on", "-global", "ICH9-LPC.disable_s3=1",
             "-drive", "if=pflash,format=raw,unit=0,readonly=on,file=" + CODE,
             "-drive", "if=pflash,format=raw,unit=1,file=" + mine,
             "-drive", "id=root,format=raw,if=none,file=" + path(name + ".root"), "-device", "piix3-ide,id=piix",
             "-device", "ide-hd,drive=root,bus=piix.0,unit=0",
             "-drive", "id=cd,format=raw,if=none,media=cdrom,readonly=on,file=" + iso,
             "-device", "ide-cd,drive=cd,bus=ide.1,bootindex=0",
             "-nic", "none", "-serial", "stdio", "-display", "none", "-no-reboot"],
            stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
    try:
        end = time.time() + TIMEOUT
        while time.time() < end:
            time.sleep(0.5)
            with open(log, "rb") as f:
                text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", f.read().decode("latin-1"))
            if never and never in text:
                return "it booted"
            if re.search(want, text):
                return None
            if qemu.poll() is not None:
                return "QEMU ended"
        return "nothing in %d s that matches %s" % (TIMEOUT, want)
    finally:
        qemu.kill()
        qemu.wait()
        os.remove(path(name + ".root"))


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    strangers = path("strangers-keys")
    run("tools/make_keys.sh", strangers, "secureboot")
    ours = firmware("ours.fd", *(os.path.join(KEYS, k + ".crt") for k in ("PK", "KEK", "db")))
    run("tools/make_secure_iso.sh", "build/kernel", "limine.conf", strangers, path("stranger.iso"))
    changed_efi = patched("secure.iso", "changed-efi.iso", b"This program cannot be run in DOS mode", b"This program cannot be run in DOS m0de")
    # (Any change will do. This one shows on the serial port if it does boot.)
    changed_kernel = patched("secure.iso", "changed-kernel.iso", b"Hello from my kernel!", b"Hello from no kernel!")
    # A command line of one's own: the menu's file, not the kernel.
    changed_config = patched("secure.iso", "changed-config.iso", b"cmdline: recovery", b"cmdline: selftest")

    never = "Hello from "                             # my kernel, or no kernel
    cases = [
        ("signed", "secure.iso boots, and the kernel takes its signed module", "secure.iso", MODULE, None),
        ("unsigned", "myos.iso, which is not signed: the firmware refuses", "myos.iso", FIRMWARE_NO, never),
        ("stranger", "signed with another key: the firmware refuses", path("stranger.iso"), FIRMWARE_NO, never),
        ("changed-efi", "one byte of Limine changed: the firmware refuses", changed_efi, FIRMWARE_NO, never),
        ("changed-config", "limine.conf changed: Limine refuses", changed_config, LIMINE_NO, never),
        ("changed-kernel", "the kernel changed: Limine refuses", changed_kernel, LIMINE_NO, never),
    ]
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(max(1, min(len(cases), (os.cpu_count() or 2) - 1))) as pool:
        results = [(c, pool.submit(boot, c[0], c[2], ours, c[3], c[4])) for c in cases]
        for (name, what, *_), result in results:
            problem = result.result()
            print("  %s %s%s" % ("FAILED" if problem else "ok    ", what, ": " + problem if problem else ""), flush=True)
            failed += problem is not None
    print("secureboottest: %s" % ("%d FAILED (logs in %s)" % (failed, WORK) if failed else "all passed"))
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
