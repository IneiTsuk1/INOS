#!/usr/bin/env python3
"""The system call tables: what the headers, the kernel and the docs say.

    tools/syscall_docs.py          write docs/syscall-table.md
    tools/syscall_docs.py check    is it up to date, and is docs/syscalls.md?
                                   And does every call go through usercopy.c?

The table is made from include/inos/syscalls.h (the numbers) and src/ (which
function answers each, and what the comment above it says). docs/syscalls.md
is written by hand: the check makes sure that it has every call that the
kernel answers, once, under its right number, and calls none of them missing.

The check also looks for code that touches a program's memory by itself: only
kernel/mm/virtual/usercopy.c may, because it alone checks the address (docs/syscall-audit.md).

Python's standard library only."""
import glob, re, sys

TABLE = "docs/syscall-table.md"
# A handler, on one line or with its closing brace in the first column.
FUNCTION = r"^(?:static )?int64_t (sys_\w+)\(struct interrupt_frame \*f\) \{(.*?)(?:\}$|^\})"
# syscall_dispatch does this one itself: it has no entry in the table.
DISPATCHER = { "SYS_SIGRETURN": ("syscall_dispatch", "sigreturn") }


def read(path):
    with open(path) as f:
        return f.read()


def numbers():
    """{ "SYS_READ": 0, ... } from the header's enum."""
    text = re.sub(r"/\*.*?\*/", "", read("include/inos/syscalls.h"), flags=re.S)
    return {n: int(v) for n, v in re.findall(r"\b(SYS_\w+)\s*=\s*(\d+)", text) if n != "SYS_COUNT"}


def answered():
    """{ "SYS_READ": ("sys_read", "read"), ... } from the kernel's table."""
    text = read("kernel/syscall/syscall.c")
    found = {n: (fn, name) for n, fn, name in
             re.findall(r"^\s+CALL\w*\((SYS_\w+), (\w+), \"(\w+)\"\)", text, flags=re.M)}
    return {**found, **DISPATCHER}


def functions():
    """{ "sys_read": (file, how many arguments it looks at) }"""
    found = {"syscall_dispatch": ("kernel/syscall/syscall.c", 0)}
    for path in sorted(glob.glob("src/*.c") + glob.glob("kernel/**/*.c", recursive=True)):
        for m in re.finditer(FUNCTION, read(path), flags=re.S | re.M):
            used = [int(n) for n in re.findall(r"\bARG(\d)\b", m[2])]
            found[m[1]] = (path, max(used, default=0))
    return found


def documented():
    """[ (number, name, status) ] from the hand-written tables."""
    rows = []
    for line in read("docs/syscalls.md").splitlines():
        m = re.match(r"\| (\d[\d, -]*) \| (.*?) \| ([^|]*?) \|", line)
        if not m:
            continue
        which = []
        for part in m[1].split(","):
            ends = [int(n) for n in part.split("-")]
            which += range(ends[0], ends[-1] + 1)
        names = re.findall(r"`(\w+)", m[2])
        if len(which) != len(names):
            sys.exit("docs/syscalls.md: %d numbers but %d names: %s" % (len(which), len(names), line[:70]))
        # The list of inos's own calls has no status, and names some a second time.
        own = line.count(" | ") == 2 or m[3] == "inos's own"
        rows += [(n, name, "inos's own" if own else m[3]) for n, name in zip(which, names)
                 if not (line.count(" | ") == 2 and any(n == r[0] for r in rows))]
    return rows


def table(nr, calls, where, docs):
    lines = ["# System calls by number", "",
             "Made by `tools/syscall_docs.py` from `include/inos/syscalls.h`, the table in",
             "`kernel/syscall/syscall.c` and [syscalls.md](syscalls.md), which says what each one does.",
             "Do not edit it: run `make syscall-docs` after a change. `make check-docs`, and so",
             "GitHub Actions, fails when it is out of date.", "",
             "| # | Name in the header | Call | Arguments | Kernel function | In | Status |",
             "| ---: | --- | --- | ---: | --- | --- | --- |"]
    status = {n: s for n, _, s in docs}
    for name, n in sorted(nr.items(), key=lambda item: item[1]):
        if name in calls:
            fn, call = calls[name]
            path, count = where[fn]
            lines.append("| %d | `%s` | `%s` | %d | `%s` | [%s](../%s) | %s |" % (
                n, name, call, count, fn, path, path, status.get(n, "")))
        else:
            lines.append("| %d | `%s` | | | | | no: `ENOSYS` |" % (n, name))
    return "\n".join(lines) + "\n"


def user_pointers():
    """What is wrong with how the kernel reaches programs' memory: a list."""
    wrong = []
    for path in sorted(glob.glob("src/*.[ch]") + glob.glob("kernel/**/*.[ch]", recursive=True)):
        # Without comments, and without the calls that are wrong on purpose
        # (make DEMO_BUGS=1). Line numbers stay.
        blank = lambda m: re.sub(r"[^\n]", " ", m[0])
        text = re.sub(r"/\*.*?\*/", blank, read(path), flags=re.S)
        text = re.sub(r"^#ifdef INOS_DEMO_BUGS$.*?^#endif", blank, text, flags=re.S | re.M)
        line = lambda at: "%s:%d: " % (path, text.count("\n", 0, at) + 1)
        if path not in ("kernel/mm/virtual/usercopy.c", "kernel/arch/x86_64/cpu/protect.h"):
            for m in re.finditer(r"\buser_access_begin\b|\bstac\b", text):
                wrong.append(line(m.start()) + "only kernel/mm/virtual/usercopy.c may open user memory")
        for f in re.finditer(r"^(?:static )?\w[\w ]*\*?\w+\(struct interrupt_frame \*\w+\) \{(.*?)(?:\}$|^\})", text,
                             flags=re.S | re.M):
            # The arguments, and the variables that hold one.
            names = ["ARG\\d"] + re.findall(r"\b(\w+) = ARG\d\b", f[1])
            for m in re.finditer(r"\*\s*\)\s*\(*\s*(?:%s)\b" % "|".join(names), f[1]):
                wrong.append(line(f.start(1) + m.start()) + "a program's address made into a pointer")
    return wrong


def main():
    nr, calls, where, docs = numbers(), answered(), functions(), documented()
    wrong = []
    by_number = {n: name for name, n in nr.items()}
    if len(by_number) != len(nr):
        wrong.append("syscalls.h gives one number to two calls")
    for name in calls:
        if name not in nr:
            wrong.append("%s is in the kernel's table but not in the header" % name)
    seen = {}
    for n, name, status in docs:
        if n in seen:
            wrong.append("syscalls.md has number %d twice" % n)
        seen[n] = status
        header = by_number.get(n)
        kernel = calls.get(header, (None, None))[1]
        if header is None:
            wrong.append("syscalls.md: there is no call number %d (%s)" % (n, name))
        elif kernel is None and status != "no":
            wrong.append("syscalls.md: %d (%s) is not implemented" % (n, name))
        elif kernel is not None and status == "no":
            wrong.append("syscalls.md: %d (%s) is implemented" % (n, name))
        elif name not in (kernel, header[4:].lower()):
            wrong.append("syscalls.md: %d is %s, not %s" % (n, kernel or header, name))
    for name in calls:
        if name in nr and nr[name] not in seen:
            wrong.append("syscalls.md: nothing about %d (%s)" % (nr[name], calls[name][1]))
    wrong += user_pointers()
    for line in wrong:
        print("syscall docs: " + line)
    text = table(nr, calls, where, docs)
    if sys.argv[1:] == ["check"]:
        try:
            current = read(TABLE)
        except FileNotFoundError:
            current = ""
        if current != text:
            print("syscall docs: %s is out of date: run make syscall-docs" % TABLE)
            wrong.append("")
        if not wrong:
            print("syscall docs: all %d calls that the kernel answers are described" % len(calls))
    else:
        with open(TABLE, "w") as f:
            f.write(text)
        print("wrote " + TABLE)
    sys.exit(1 if wrong else 0)


if __name__ == "__main__":
    main()
