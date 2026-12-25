#!/usr/bin/env python3
"""Benchmarks, compared with another version (item 77; make bench).

    tests/benchmark.py OUT RUNS [BASE]

runs tests/bench.sh RUNS times in this folder's test.iso and root.img, and as
often in BASE's (another checkout, already built) if it is given, in turns, so
that whatever else the computer does slows down both. Each number is the best
of its runs: noise mostly makes a run slower. The table goes to standard
output and, in GitHub Actions, to the job's summary. A number gets a
warning if it is more than SLOWER worse than BASE's and even its best run was
worse than BASE's worst one: single runs of the same code differ by a factor of
two. It is a warning, not a failure: a reason to look, no more.

The logs stay in OUT. Python's standard library only."""
import os, re, subprocess, sys

SLOWER = 0.30

NUMBER = r"\s*([\d.]+)"
# Name, how to find it, its unit, and whether less is better. With a section, only
# the lines after that command count.
MEASURES = [
    ("memcpy", None, r"memcpy  " + NUMBER, "MiB/s", False),
    ("memset", None, r"memset  " + NUMBER, "MiB/s", False),
    ("read /bin, cold cache", None, r"read /bin pass 1 .* in" + NUMBER, "ms", True),
    ("read /bin, cached", None, r"read /bin pass 3 .* in" + NUMBER, "ms", True),
    ("kmalloc and kfree, 1 CPU", None, r"slab caches:" + NUMBER, "ns", True),
    ("kmalloc and kfree, 4 CPUs", None, r"slab caches:.*1 CPU," + NUMBER, "ns", True),
    ("page allocated and freed", None, r"page alloc\+free" + NUMBER, "cycles", True),
    ("system call", None, r"\nsyscall:" + NUMBER, "cycles", True),
    ("clock_gettime, time page", None, r"by system call," + NUMBER, "cycles", True),
    ("malloc and free", None, r"malloc\+free: .* ms," + NUMBER, "cycles", True),
    ("page fault", None, r"on demand" + NUMBER, "cycles", True),
    ("program started and ended", None, r"spawn \+ wait:" + NUMBER, "cycles", True),
    ("pipe, 4 KiB writes", None, r"pipe,  4096-byte writes:" + NUMBER, "MB/s", False),
    ("pipe, 64 KiB writes", None, r"pipe, 65536-byte writes:" + NUMBER, "MB/s", False),
]
for place, name in (("/tmp", "tmpfs"), ("/home", "ext2 on IDE"), ("/fat", "FAT32 on IDE"), ("/mnt/vda1", "ext2 on virtio")):
    MEASURES.append((name + ", write", "run diskbench " + place, r"write 4 KiB pieces" + NUMBER, "MB/s", False))
    MEASURES.append((name + ", read cached", "run diskbench " + place, r"read it again" + NUMBER, "MB/s", False))


def numbers(log):
    text = log.replace("\r", "")
    found = {}
    for name, section, pattern, unit, less in MEASURES:
        part = text
        if section:
            at = text.find("selftest> " + section)
            if at < 0:
                continue
            end = text.find("\nselftest", at + 1)
            part = text[at:end if end > 0 else len(text)]
        m = re.search(pattern, part)
        if m:
            found[name] = float(m.group(1))
    return found


def run(folder, out):
    """One boot of the version in `folder`: its numbers."""
    os.makedirs(out, exist_ok=True)
    log = os.path.join(out, "bench.log")
    subprocess.run(["make", "-s", "bench-once", "TESTDIR=" + out, "BENCH_FROM=" + folder],
                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL)
    with open(log, errors="replace") as f:
        text = f.read()
    if "selftest: PASS" not in text:
        print("benchmark: a command failed in %s; see %s" % (folder, log))
    return numbers(text)


def best(runs):
    result = {}
    for name, _, _, _, less in MEASURES:
        values = [r[name] for r in runs if name in r]
        if values:
            result[name] = min(values) if less else max(values)
    return result


def apart(name, less, new_runs, base_runs):
    """Whether every run of this version did worse than every run of the base."""
    new = [r[name] for r in new_runs if name in r]
    old = [r[name] for r in base_runs if name in r]
    return min(new) > max(old) if less else max(new) < min(old)


def show(value):
    return "%d" % value if value >= 100 else "%.1f" % value


def main():
    out, count, base = sys.argv[1], int(sys.argv[2]), sys.argv[3] if len(sys.argv) > 3 else None
    new_runs, base_runs = [], []
    for i in range(count):
        if base:
            base_runs.append(run(base, os.path.join(out, "base%d" % i)))
        new_runs.append(run(".", os.path.join(out, "new%d" % i)))
    new, old = best(new_runs), best(base_runs)
    lines = ["### Benchmarks", "", "Best of %d runs under QEMU%s." % (
        count, "; marked where every run was worse than the base's and the best by more than %d%%" % (SLOWER * 100) if base else ""), ""]
    if base:
        lines += ["| | This version | Base | Change |", "| --- | ---: | ---: | --- |"]
    else:
        lines += ["| | This version |", "| --- | ---: |"]
    missing = []
    for name, _, _, unit, less in MEASURES:
        if name not in new:
            missing.append(name)
            continue
        row = "| %s | %s %s |" % (name, show(new[name]), unit)
        if base and name in old and old[name] and new[name]:
            speed = old[name] / new[name] if less else new[name] / old[name]     # 2: twice as fast
            slow = speed < 1 / (1 + SLOWER) and apart(name, less, new_runs, base_runs)
            change = "%.0f%% %s" % (abs(speed - 1) * 100 if speed >= 1 else (1 / speed - 1) * 100, "faster" if speed >= 1 else "slower")
            row += " %s %s | %s |" % (show(old[name]), unit, "**" + change + "** ⚠" if slow else change)
            if slow and os.environ.get("GITHUB_ACTIONS"):
                print("::warning title=Slower than the base::%s: %s %s, was %s" % (name, show(new[name]), unit, show(old[name])))
        elif base:
            row += " | |"
        lines.append(row)
    table = "\n".join(lines) + "\n"
    print(table)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as f:
            f.write(table)
    if missing:                                     # what they print has changed
        print("benchmark: not found: %s (tests/benchmark.py, MEASURES)" % ", ".join(missing))
        sys.exit(1)


if __name__ == "__main__":
    main()
