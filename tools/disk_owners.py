#!/usr/bin/env python3
"""Owners and permissions for the root disk (item 71).

mke2fs -d copies a folder with the owners and modes the files have on the
machine that builds it: the builder's user id, and whatever their umask
gave. This writes a debugfs script that sets them as inos expects:
everything belongs to root, directories are 0755, files 0644 (0755 if they
can be run), except for the paths in SPECIAL below.

    disk_owners.py FOLDER > script; debugfs -w -f script root.img
"""
import os
import stat
import sys

# path: (uid, gid, mode). A directory's rule also covers what is inside it
# (with the default modes) unless a longer path says otherwise.
SPECIAL = {
    "/etc/shadow": (0, 0, 0o600),        # the password hashes: root only
    "/bin/su": (0, 0, 0o4755),           # set-user-id root
    "/bin/passwd": (0, 0, 0o4755),       # set-user-id root
    "/root": (0, 0, 0o700),              # root's home
    "/home/guest": (1000, 1000, 0o755),  # the guest account's home
    "/tmp": (0, 0, 0o1777),              # under the tmpfs mount, as on any Unix
}


def rule_for(path):
    """The SPECIAL entry for path, or for the closest directory above it."""
    best = None
    for key in SPECIAL:
        if path == key or path.startswith(key + "/"):
            if best is None or len(key) > len(best):
                best = key
    return best


def main():
    top = sys.argv[1]
    for folder, dirs, files in os.walk(top):
        dirs.sort()
        for name in sorted(dirs) + sorted(files):
            full = os.path.join(folder, name)
            path = "/" + os.path.relpath(full, top)
            if any(c.isspace() or c == '"' for c in path):
                sys.exit(f"disk_owners: no spaces in disk paths, please: {path}")
            info = os.lstat(full)
            if stat.S_ISLNK(info.st_mode):
                kind, mode = 0o120000, 0o777
            elif stat.S_ISDIR(info.st_mode):
                kind, mode = 0o040000, 0o755
            else:
                kind, mode = 0o100000, 0o755 if info.st_mode & 0o111 else 0o644
            uid = gid = 0
            key = rule_for(path)
            if key is not None:
                uid, gid, special_mode = SPECIAL[key]
                if key == path:
                    mode = special_mode
            print(f"sif {path} uid {uid}")
            print(f"sif {path} gid {gid}")
            print(f"sif {path} mode 0{kind | mode:o}")
    # The top directory itself.
    print("sif / uid 0")
    print("sif / gid 0")
    print("sif / mode 040755")


if __name__ == "__main__":
    main()
