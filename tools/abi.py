#!/usr/bin/env python3
"""The system call ABI, as it was published: nothing in it may change.

    tools/abi.py          record what is new in the headers, in kernel/syscall/abi_check.c
    tools/abi.py check    is everything recorded, and still as it was?

The headers are include/inos/syscalls.h, errno.h and abi.h. The record is C: a
_Static_assert for each number, constant, structure and field, which the kernel
is compiled with. So the compiler, not this script, proves that the layouts are
what the record says. docs/abi.md has the rules.

Something new is added to the record, and raises INOS_ABI_MINOR. A difference is
refused, unless INOS_ABI_MAJOR was raised by hand: then the record starts again.

Python's standard library only."""
import re, sys

HEADERS = ["include/inos/syscalls.h", "include/inos/errno.h", "include/inos/abi.h"]
ABI = "include/inos/abi.h"
RECORD = "kernel/syscall/abi_check.c"
# Calls that went away. Their numbers are never used again.
RETIRED = [201, 202, 203, 206, 207]
# All flags of a kind, together: they may gain bits, and lose none.
SETS = {"DENY_ALL", "CAP_ALL", "CAP_MANAGE"}
# The versions themselves, and how many calls there may be.
NOT_RECORDED = {"INOS_ABI_MAJOR", "INOS_ABI_MINOR", "INOS_ABI_VERSION", "SYS_COUNT"}
SIZES = {"char": 1, "int8_t": 1, "uint8_t": 1, "short": 2, "int16_t": 2, "uint16_t": 2,
         "int": 4, "int32_t": 4, "uint32_t": 4, "int64_t": 8, "uint64_t": 8}


def fail(text):
    sys.exit("abi: " + text)


def read(path):
    with open(path) as f:
        return f.read()


def without_comments(path):
    return re.sub(r"/\*.*?\*/", " ", read(path), flags=re.S)


def number(text, known):
    """The value of a constant: numbers and other constants, with C's operators."""
    def one(m):
        word = m[0]
        if word[0].isdigit():
            digits = word.rstrip("uUlL")
            octal = re.fullmatch(r"0[0-7]+", digits)
            return str(int(digits, 8 if octal else 0))
        if word not in known:
            fail("what is %s in \"%s\"?" % (word, text.strip()))
        return str(known[word])
    return eval(re.sub(r"\w+", one, text), {"__builtins__": {}})


def headers():
    """(constants, structures): { name: value }, and
    { name: (size, [(field, offset, size)], its size field comes first) }"""
    constants, structures = {}, {}
    for path in HEADERS:
        text = without_comments(path)
        for name, value in re.findall(r"^#define (\w+)[ \t]+(\S.*)$", text, flags=re.M):
            value = number(value, constants)
            if constants.get(name, value) != value:
                fail("%s has two values" % name)
            constants[name] = value
        for name, value in re.findall(r"\b(SYS_\w+)\s*=\s*(\d+)", text):
            constants[name] = int(value)
        for name, body in re.findall(r"^struct (\w+) \{(.*?)^\};", text, flags=re.S | re.M):
            structures[name] = layout(name, body, constants)
    return constants, structures


def layout(name, body, constants):
    """Where C puts the fields: each at a multiple of its own size."""
    at, widest, fields = 0, 1, []
    for declaration in filter(None, (d.strip() for d in body.split(";"))):
        kind, names = declaration.split(None, 1)
        if kind not in SIZES:
            fail("struct %s: %s is no type of a fixed size (docs/abi.md)" % (name, kind))
        for field in names.split(","):
            field, count = re.fullmatch(r"\s*(\w+)(?:\[(\w*)\])?\s*", field).groups()
            one = SIZES[kind]
            at = (at + one - 1) // one * one
            widest = max(widest, one)
            size = one * (1 if count is None else number(count, constants) if count else 0)
            fields.append((field, at, size))
            at += size
    return ((at + widest - 1) // widest * widest, fields, bool(fields) and fields[0][0] == "size")


def holes(structure):
    """Bytes that no field names: what is in them is anyone's guess."""
    size, fields, _ = structure
    at = 0
    for _, offset, length in fields:
        if offset != at:
            return True
        at = offset + length
    return at != size


def recorded(text):
    """What the record has: { what: value }, in order, and its version."""
    found = {}
    for what, value in re.findall(r"^_Static_assert\((.*?) (?:==|>=) (-?\d+)(?:ull)?, ", text, flags=re.M):
        found[what] = int(value)
    version = re.search(r"^/\* Version (\d+)\.(\d+) \*/$", text, flags=re.M)
    return found, (int(version[1]), int(version[2])) if version else None


def wanted(constants, structures):
    """The same from the headers."""
    found = {name: value for name, value in constants.items() if name not in NOT_RECORDED}
    for name, (size, fields, _) in structures.items():
        found["sizeof(struct %s)" % name] = size
        for field, offset, length in fields:
            found["offsetof(struct %s, %s)" % (name, field)] = offset
            if length:
                found["sizeof(((struct %s *)0)->%s)" % (name, field)] = length
    return found


def write_record(found, structures, version):
    lines = ["/* The system call ABI as programs know it: made by tools/abi.py (make abi).",
             "   Do not edit it, and do not make it fit when it stops the build: then a header",
             "   no longer says what programs were built with. docs/abi.md has the rules. */",
             "#include <stddef.h>", "#include <inos/abi.h>", "#include <inos/errno.h>",
             "#include <inos/syscalls.h>", "",
             "/* Version %d.%d */" % version]
    for what, value in found.items():
        # A structure that starts with its size may grow, and a set too (docs/abi.md).
        struct = re.fullmatch(r"sizeof\(struct (\w+)\)", what)
        grows = what in SETS or (struct and struct[1] in structures and structures[struct[1]][2])
        lines.append('_Static_assert(%s %s %d%s, "the ABI changed (docs/abi.md)");' % (
            what, ">=" if grows else "==", value, "ull" if value > 0x7FFFFFFFFFFFFFFF else ""))
    with open(RECORD, "w") as f:
        f.write("\n".join(lines) + "\n")


def main():
    constants, structures = headers()
    now = wanted(constants, structures)
    version = (constants["INOS_ABI_MAJOR"], constants["INOS_ABI_MINOR"])
    try:
        old, old_version = recorded(read(RECORD))
    except FileNotFoundError:
        old, old_version = {}, None
    checking = sys.argv[1:] == ["check"]
    wrong = []
    for name, value in constants.items():
        if name.startswith("SYS_") and value in RETIRED:
            wrong.append("%s has the number of a call that went away: take another" % name)
    if old_version and version[0] == old_version[0]:
        for what, value in old.items():
            if what not in now:
                wrong.append("%s is gone" % what)
            elif what in SETS and now[what] & value == value:
                continue
            elif now[what] != value:
                struct = re.fullmatch(r"sizeof\(struct (\w+)\)", what)
                if struct and structures[struct[1]][2] and now[what] > value:
                    continue
                wrong.append("%s was %d and is now %d" % (what, value, now[what]))
        for name, structure in structures.items():
            if "sizeof(struct %s)" % name not in old and holes(structure):
                wrong.append("struct %s has holes between its fields: name them" % name)
    if wrong:
        for line in wrong:
            print("abi: " + line)
        fail("programs that exist would break (docs/abi.md)")
    new = [what for what in now if now[what] != old.get(what)]
    if checking:
        if new:
            fail("%s%s not recorded: run make abi" % (
                new[0], " is" if len(new) == 1 else " and %d more are" % (len(new) - 1)))
        if version != old_version:
            fail("version %d.%d is not the recorded %d.%d: run make abi" % (version + old_version))
        print("abi: version %d.%d, all %d numbers and layouts as they were" % (version + (len(now),)))
        return
    if not new and version == old_version:
        print("abi: nothing new")
        return
    if old_version and version[0] == old_version[0]:
        version = (version[0], old_version[1] + 1)
        text = re.sub(r"(#define INOS_ABI_MINOR\s+)\d+", r"\g<1>%d" % version[1], read(ABI))
        with open(ABI, "w") as f:
            f.write(text)
    # What was there keeps its place, so that a change shows only what is new.
    kept = {what: now[what] for what in old if what in now}
    write_record({**kept, **now}, structures, version)
    print("abi: version %d.%d recorded in %s, %d new" % (version + (RECORD, len(new))))


if __name__ == "__main__":
    main()
