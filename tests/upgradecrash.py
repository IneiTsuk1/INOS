#!/usr/bin/env python3
"""The power fails while two apps are being upgraded: are both old or both new?

    upgradecrash.py WORKDIR [POINTS [SEED]]        (make upgradecrashtest)

Installs two apps of the first catalogue in /tests/packages, then upgrades them
to the second one's on a disk whose every write and flush QEMU logs. As in
crash.py, it makes the disk that a power cut would have left at many moments.
On each, e2fsck must find nothing to repair, and what is there must be whole:
the apps, or a plan and all that it needs (docs/packages.md). inos then starts
from one disk of each kind that came up, finishes the change, and
`packagetest upgrade` looks at the result."""
import concurrent.futures
import os
import random
import re
import shutil
import subprocess
import sys

from crash import QEMU, crash_images, tool

APPS = {"testbase": ("1.9", "1.10"), "testtool": ("1.0", "2.0")}
SETUP = """run cp /tests/packages/test.pub /etc/app-keys/test.pub
save /etc/app-sources test = /tests/packages/v1
run app install testtool
save /etc/app-sources test = /tests/packages/v2
sync
"""
UPGRADE = "run packagetest upgrade\n"          # the second time it looks at what is there
MOST_BOOTS = 6


def set_script(work, image, script):
    """Its self-test. Not after a crash: the journal would undo what debugfs writes."""
    with open(f"{work}/script", "w") as f:
        f.write(script)
    tool("debugfs", "-w", "-R", "rm /tests/selftest.sh", image)
    tool("debugfs", "-w", "-R", f"write {work}/script /tests/selftest.sh", image)


def boot(log, *disk):
    """Start inos from the disk that these arguments of QEMU describe: did its self-test pass?"""
    result = subprocess.run([*QEMU, "-cdrom", "test.iso", *disk, "-device", "ide-hd,drive=root,bus=piix.0,unit=0"],
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    text = result.stdout.decode(errors="replace").replace("\r", "")
    with open(log, "w") as f:
        f.write(text)
    return result.returncode == 1 and "selftest: PASS" in text, text


def plain(image):
    return "-drive", f"id=root,file={image},format=raw,if=none"


def show(image, path):
    return tool("debugfs", "-R", f"cat {path}", image, ok=None).stdout


def version(image, folder):
    """Of the app in this folder: None if there is none, "broken" if it is not whole."""
    found = re.search(r"^version = (\S+)$", show(image, f"{folder}/manifest"), re.M)
    if not found:
        return None
    size = re.search(r"Size: (\d+)", tool("debugfs", "-R", f"stat {folder}/app.elf", image, ok=None).stdout)
    return found[1] if size and int(size[1]) == os.path.getsize("user/build/cat.elf") else "broken"


def look(image):
    """What is there: each app's version in its place, new and old; and is there a plan?"""
    state = tuple(tuple(version(image, f"/apps/{place}{app}") for place in ("", ".change/new/", ".change/old/")) for app in APPS)
    return state, show(image, "/apps/.change/plan").endswith("\nend\n")


def problem_with(state, plan):
    for (app, (old, new)), (here, fresh, aside) in zip(APPS.items(), state):
        # With a plan the change will be finished: the new one has to be somewhere.
        # Without one it is finished or has not begun: one has to be in its place.
        if plan and new not in (here, fresh):
            return f"{app} {new} is lost"
        if not plan and here not in (old, new):
            return f"{app} is {here}"
    if not plan and len({here == new for (_, new), (here, _, _) in zip(APPS.values(), state)}) != 1:
        return "one app is old and one is new"
    return None


def main():
    work = sys.argv[1]
    points = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    rng = random.Random(int(sys.argv[3]) if len(sys.argv) > 3 else 1)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    base, disk, log, crashed = (f"{work}/{name}" for name in ("base.img", "disk.img", "writes", "crash.img"))
    shutil.copyfile("testroot.img", base)
    set_script(work, base, SETUP)
    ok, text = boot(f"{work}/setup.log", *plain(base))
    if not ok:
        sys.exit(f"the first install FAILED: see {work}/setup.log\n{text[-1500:]}")
    tool("e2fsck", "-p", base, ok=(0, 1))
    set_script(work, base, UPGRADE)
    shutil.copyfile(base, disk)
    open(log, "w").close()
    ok, text = boot(f"{work}/upgrade.log", "-blockdev", "driver=blklogwrites,node-name=root,log-sector-size=512,file.driver=raw,"
                    f"file.file.driver=file,file.file.filename={disk},log.driver=file,log.filename={log}")
    if not ok:
        sys.exit(f"the upgrade FAILED: see {work}/upgrade.log\n{text[-1500:]}")

    failures, kinds = 0, {}
    for moment, total, image in crash_images(base, log, points, rng):
        with open(crashed, "wb") as f:
            f.write(image)
        first = tool("e2fsck", "-p", crashed, ok=None)
        second = tool("e2fsck", "-fn", crashed, ok=None)
        state, plan = look(crashed)
        problem = first.stdout + second.stdout if first.returncode > 1 or second.returncode else problem_with(state, plan)
        if problem:
            failures += 1
            print(f"power cut after write {moment} of {total}: FAILED: {problem[-1500:]}\n  {state}, plan: {plan}")
        elif (state, plan) not in kinds:
            kept = f"{work}/kind{len(kinds)}.img"
            with open(kept, "wb") as f:             # as the power cut left it, for inos to repair
                f.write(image)
            kinds[state, plan] = [kept, moment, 0]
        if not problem:
            kinds[state, plan][2] += 1
    for (state, plan), (kept, moment, count) in kinds.items():
        print(f"{count:3} times: {state}{', and a plan' if plan else ''}")
    if not any(plan for _, plan in kinds) or len(kinds) < 3:
        failures += 1
        print("FAILED: no power cut came in the middle of the change: more POINTS, or another SEED")

    chosen = sorted(kinds.items(), key=lambda kind: not kind[0][1])[:MOST_BOOTS]       # those with a plan first
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        jobs = [(kind, pool.submit(boot, f"{work}/boot{i}.log", *plain(kind[1][0]))) for i, kind in enumerate(chosen)]
        for ((state, plan), (kept, moment, _)), job in jobs:
            ok, text = job.result()
            ended = re.search(r"packagetest: the apps are (\w+)", text)
            right = ok and ended and (ended[1] == "new" if plan else ended[1] in ("old", "new"))
            print(f"inos after the cut at write {moment}: the apps are {ended[1] if ended else 'unknown'}{'' if right else ': FAILED'}")
            failures += not right
    if failures:
        sys.exit(f"{failures} upgrade crash tests FAILED")
    print("Upgrade crash tests passed.")


main()
