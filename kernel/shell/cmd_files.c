/* Commands for files and directories. */
#include <stdint.h>
#include "shell.h"
#include "print.h"
#include "string.h"
#include "vfs.h"
#include "heap.h"
#include "line.h"
#include "path.h"
#include "rtc.h"
#include "console.h"
#include "keyboard.h"
#include "match.h"
#include "vars.h"

/* ---- Where am I? -------------------------------------------------------- */

static char previous_dir[PATH_MAX] = "/";       /* for "cd -" */

static void cmd_pwd(int argc, char **argv) {
    (void)argc; (void)argv;
    kprintf("%s\n", shell_cwd());
}

static void cmd_cd(int argc, char **argv) {
    const char *home = var_get("HOME", 4);
    const char *target = argc > 1 ? argv[1] : home ? home : "~";   /* no argument: go home */
    char path[PATH_MAX];
    if (strcmp(target, "-") == 0) {
        memcpy(path, previous_dir, sizeof(path));
        kprintf("%s\n", path);                           /* "cd -" says where it went */
    } else if (!shell_path(target, path)) {
        return;
    }
    struct vfs_node dir;
    if (!vfs_find(path, &dir) || !dir.is_directory) {
        shell_error("cd: no such directory: %s\n", target);
        return;
    }
    memcpy(previous_dir, shell_cwd(), strlen(shell_cwd()) + 1);
    shell_set_cwd(path);
}

static void cmd_mounts(int argc, char **argv) {
    (void)argc; (void)argv;
    vfs_list_mounts();
}

/* ---- ls ----------------------------------------------------------------- */

/* The entries of one directory, gathered so they can be sorted. */
struct listing {
    struct vfs_node *entries;
    int count, capacity;
    bool all;                                    /* -a: hidden names too */
};

static bool add_entry(struct listing *l, const struct vfs_node *entry) {
    if (l->count == l->capacity) {               /* full: make room for twice as many */
        int capacity = l->capacity ? l->capacity * 2 : 16;
        struct vfs_node *bigger = kmalloc(capacity * sizeof(struct vfs_node));
        if (bigger == NULL) return false;
        memcpy(bigger, l->entries, l->count * sizeof(struct vfs_node));
        kfree(l->entries);
        l->entries = bigger;
        l->capacity = capacity;
    }
    l->entries[l->count++] = *entry;
    return true;
}

static bool collect(const struct vfs_node *entry, void *context) {
    struct listing *l = context;
    if (entry->name[0] == '.' && !l->all) return true;   /* hidden: skip */
    return add_entry(l, entry);
}

/* "drwxr-xr-x" from a mode: d for a directory, l for a symbolic link. */
static void mode_string(uint16_t mode, char *out) {
    uint16_t type = mode & VFS_MODE_TYPE;
    out[0] = type == VFS_MODE_DIRECTORY ? 'd' : type == VFS_MODE_LINK ? 'l' : '-';
    const char *letters = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) out[1 + i] = (mode & (0400 >> i)) ? letters[i] : '-';
    out[10] = '\0';
}

static void print_long(const struct vfs_node *e) {
    char mode[11];
    mode_string(e->mode, mode);
    struct date_time t;
    unix_to_date(e->mtime, &t);
    kprintf("%s %2u %8lu %d-%02d-%02d %02d:%02d  %s%s", mode, e->links, e->size,
            t.year, t.month, t.day, t.hour, t.minute, e->name, e->is_directory ? "/" : "");
    /* A link also shows where it points: "docs -> /home/notes". */
    char target[PATH_MAX];
    if (vfs_is_link(e) && e->size < sizeof(target) &&
        vfs_read(e, 0, target, e->size) == (int64_t)e->size) {
        target[e->size] = '\0';
        kprintf(" -> %s", target);
    }
    kprintf("\n");
}

/* What ls puts after a name: / for a directory, @ for a symbolic link. */
static const char *name_mark(const struct vfs_node *e) {
    return e->is_directory ? "/" : vfs_is_link(e) ? "@" : "";
}

struct ls_options {
    bool all, long_format, reverse;
};

/* Sort a listing by name, then print it. */
static void print_listing(struct listing *l, const struct ls_options *o) {
    /* Insertion sort: fine for a few hundred entries. */
    for (int i = 1; i < l->count; i++) {
        struct vfs_node e = l->entries[i];
        int j = i - 1;
        while (j >= 0 && (strcmp(l->entries[j].name, e.name) > 0) != o->reverse) {
            l->entries[j + 1] = l->entries[j];
            j--;
        }
        l->entries[j + 1] = e;
    }

    if (o->long_format) {
        for (int i = 0; i < l->count; i++) print_long(&l->entries[i]);
    } else if (print_capturing()) {
        /* Going into a pipe or a file: one plain name per line, so that
           grep, wc and head can work on whole names. */
        for (int i = 0; i < l->count; i++) kprintf("%s\n", l->entries[i].name);
    } else {
        /* Names across the screen, as many as fit on each line. */
        size_t width = console_columns(), used = 0;
        for (int i = 0; i < l->count; i++) {
            size_t n = strlen(l->entries[i].name) + strlen(name_mark(&l->entries[i])) + 2;
            if (used > 0 && used + n > width) {
                kprintf("\n");
                used = 0;
            }
            kprintf("%s%s  ", l->entries[i].name, name_mark(&l->entries[i]));
            used += n;
        }
        if (used > 0) kprintf("\n");
    }
}

/* Print what is inside the directory `node` (found at `path`). */
static void list_directory(const char *path, struct vfs_node *node, const struct ls_options *o) {
    struct listing l = { NULL, 0, 0, o->all };
    if (o->all) {                                /* -a also shows "." and ".." */
        struct vfs_node dot = *node, dotdot;
        memcpy(dot.name, ".", 2);
        add_entry(&l, &dot);
        char parent[PATH_MAX];
        if (path_resolve(path, "..", parent) && vfs_find(parent, &dotdot)) {
            memcpy(dotdot.name, "..", 3);
            add_entry(&l, &dotdot);
        }
    }
    vfs_list(path, collect, &l);
    print_listing(&l, o);
    kfree(l.entries);
}

/* Does ls list what is inside `path`? Yes for a directory, and for a link
   to one, except with -l, which shows the link itself. */
static bool lists_as_directory(const char *path, struct vfs_node *node,
                               const struct ls_options *o) {
    if (node->is_directory) return true;
    if (!vfs_is_link(node) || o->long_format) return false;
    struct vfs_node target;
    if (!vfs_find(path, &target) || !target.is_directory) return false;
    *node = target;
    return true;
}

/* Is argv[i] a flag such as -la, rather than a path? */
static bool is_flag(const char *word) {
    return word[0] == '-' && word[1] != '\0';
}

static void cmd_ls(int argc, char **argv) {
    struct ls_options o = { false, false, false };
    int paths = 0;
    for (int i = 1; i < argc; i++) {
        if (!is_flag(argv[i])) {
            paths++;
            continue;
        }
        for (const char *f = argv[i] + 1; *f; f++) {
            if (*f == 'a') o.all = true;
            else if (*f == 'l') o.long_format = true;
            else if (*f == 'r') o.reverse = true;
            else {
                shell_error("ls: unknown option -%c\n", *f);
                shell_usage(argv[0]);
                return;
            }
        }
    }
    char path[PATH_MAX];
    struct vfs_node node;
    if (paths == 0) {                            /* no path: the working directory */
        if (shell_path(".", path) && vfs_find(path, &node)) list_directory(path, &node, &o);
        return;
    }

    /* First the files that were named, together, as "ls *.txt" wants.
       A link is shown as itself, unless it leads to a directory and -l
       was not given: then, as on Linux, ls lists that directory. */
    struct listing files = { NULL, 0, 0, true };
    for (int i = 1; i < argc; i++) {
        if (is_flag(argv[i]) || !shell_path(argv[i], path)) continue;
        if (!vfs_find_link(path, &node)) {
            shell_error("ls: no such file or directory: %s\n", argv[i]);
        } else if (!lists_as_directory(path, &node, &o)) {
            size_t n = strlen(argv[i]);          /* show the name as it was typed */
            if (n < sizeof(node.name)) memcpy(node.name, argv[i], n + 1);
            add_entry(&files, &node);
        }
    }
    print_listing(&files, &o);
    kfree(files.entries);

    /* Then each directory. With more than one path, say which is which. */
    bool printed = files.count > 0;
    for (int i = 1; i < argc; i++) {
        if (is_flag(argv[i]) || !shell_path(argv[i], path)) continue;
        if (!vfs_find_link(path, &node) || !lists_as_directory(path, &node, &o)) continue;
        if (paths > 1) kprintf("%s%s:\n", printed ? "\n" : "", argv[i]);
        list_directory(path, &node, &o);
        printed = true;
    }
}

/* ---- Walking directories ------------------------------------------------- */

/* Everything in directory `path` (hidden names too), gathered into memory
   first, so the caller can then change the directory while going through
   it. vfs_list holds the file system lock while it runs, so its callback
   must not call the VFS itself. The caller kfrees l->entries. */
static void gather(const char *path, struct listing *l) {
    *l = (struct listing){ NULL, 0, 0, true };
    vfs_list(path, collect, l);
}

/* The last name in a path: "c.txt" for "/a/b/c.txt". */
static const char *base_name(const char *path) {
    const char *name = path;
    for (const char *p = path; *p; p++) if (*p == '/' && p[1]) name = p + 1;
    return name;
}

/* ---- Reading and writing files ------------------------------------------ */

bool shell_write_file(const char *name, const char *data, size_t length, bool append) {
    char path[PATH_MAX];
    if (!shell_path(name, path)) return false;
    struct vfs_node file;
    if (!vfs_find(path, &file)) {
        if (!vfs_create(path, false, &file)) {
            shell_error("Could not create %s\n", name);
            return false;
        }
    } else if (file.is_directory) {
        shell_error("%s is a directory\n", name);
        return false;
    } else if (!append && !vfs_truncate(&file)) {
        shell_error("Could not change %s (read-only?)\n", name);
        return false;
    }
    uint64_t offset = append ? file.size : 0;
    if (length > 0 && vfs_write(&file, offset, data, length) != (int64_t)length) {
        shell_error("Could not write to %s\n", name);
        return false;
    }
    return true;
}

/* "save FILE TEXT" and "append FILE TEXT": put a line of text in a file,
   making the file if it does not exist. */
static void save_text(int argc, char **argv, bool append) {
    if (argc < 3) {
        shell_usage(argv[0]);
        return;
    }
    char text[LINE_MAX + 1];
    shell_join(argc, argv, 2, text, LINE_MAX);
    size_t length = strlen(text);
    text[length++] = '\n';                      /* a line ends with a line break */
    if (!shell_write_file(argv[1], text, length, append)) return;
    struct vfs_node file;
    char path[PATH_MAX];
    if (shell_path(argv[1], path) && vfs_find(path, &file)) {
        kprintf("%s is now %lu bytes\n", argv[1], file.size);
    }
}

static void cmd_save(int argc, char **argv) {
    save_text(argc, argv, false);
}

static void cmd_append(int argc, char **argv) {
    save_text(argc, argv, true);
}

/* touch: make an empty file, or mark an existing one as changed now. */
static void cmd_touch(int argc, char **argv) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 1; i < argc; i++) {
        char path[PATH_MAX];
        struct vfs_node file;
        if (!shell_path(argv[i], path)) continue;
        if (!vfs_find(path, &file)) {
            if (!vfs_create(path, false, &file)) shell_error("touch: could not create %s\n", argv[i]);
        } else if (file.is_directory || vfs_write(&file, file.size, "", 0) < 0) {
            /* Writing 0 bytes at the end changes nothing but the time. */
            shell_error("touch: could not change %s\n", argv[i]);
        }
    }
}

static void cmd_mkdir(int argc, char **argv) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 1; i < argc; i++) {
        char path[PATH_MAX];
        struct vfs_node dir;
        if (shell_path(argv[i], path) && !vfs_create(path, true, &dir)) {
            shell_error("mkdir: could not make %s\n", argv[i]);
        }
    }
}

/* Ask a yes-or-no question; true for y. */
static bool confirm(const char *question, const char *name) {
    /* Always on the screen, even when rm's output goes to a file. */
    shell_screen("%s %s? (y/n) ", question, name);
    int key = keyboard_getchar();
    shell_screen("%c\n", key >= ' ' && key <= '~' ? key : ' ');
    return key == 'y' || key == 'Y';
}

/* Remove `path`, and with `recursive`, everything inside it first. */
static bool remove_path(const char *path, const char *shown, bool recursive, bool ask) {
    struct vfs_node node;
    /* vfs_find_link: "rm -r link" removes the link, never what it points to. */
    if (!vfs_find_link(path, &node)) return false;
    if (node.is_directory) {
        if (!recursive) {
            shell_error("rm: %s is a directory (use rm -r, or rmdir if it is empty)\n", shown);
            return true;                         /* already explained */
        }
        struct listing l;
        gather(path, &l);
        for (int i = 0; i < l.count; i++) {
            char child[PATH_MAX];
            if (path_resolve(path, l.entries[i].name, child)) {
                remove_path(child, child, true, ask);
            }
        }
        kfree(l.entries);
    }
    if (ask && !confirm("rm: remove", shown)) return true;
    if (!vfs_remove(path)) {
        shell_error("rm: could not remove %s\n", shown);
    }
    return true;
}

static void cmd_rm(int argc, char **argv) {
    bool recursive = false, ask = false, force = false;
    int first = 1;
    while (first < argc && argv[first][0] == '-' && argv[first][1]) {
        for (const char *f = argv[first] + 1; *f; f++) {
            if (*f == 'r') recursive = true;
            else if (*f == 'i') ask = true;
            else if (*f == 'f') force = true;     /* no complaints about missing files */
            else { shell_usage(argv[0]); return; }
        }
        first++;
    }
    if (first == argc) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = first; i < argc; i++) {
        char path[PATH_MAX];
        if (!shell_path(argv[i], path)) continue;
        if (strcmp(path, "/") == 0) {
            shell_error("rm: refusing to remove /\n");
            continue;
        }
        if (!remove_path(path, argv[i], recursive, ask) && !force) {
            shell_error("rm: no such file or directory: %s\n", argv[i]);
        }
    }
}

static void cmd_rmdir(int argc, char **argv) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 1; i < argc; i++) {
        char path[PATH_MAX];
        struct vfs_node dir;
        if (!shell_path(argv[i], path)) continue;
        if (!vfs_find(path, &dir) || !dir.is_directory) shell_error("rmdir: not a directory: %s\n", argv[i]);
        else if (!vfs_remove(path)) shell_error("rmdir: could not remove %s (not empty?)\n", argv[i]);
    }
}

/* ---- Copying and moving -------------------------------------------------- */

/* Copy one file's bytes into `to`, making or emptying it first. */
static bool copy_file(const struct vfs_node *source, const char *to) {
    struct vfs_node target;
    if (vfs_find(to, &target)) {
        if (target.is_directory || !vfs_truncate(&target)) return false;
    } else if (!vfs_create(to, false, &target)) {
        return false;
    }
    uint8_t *buffer = kmalloc(4096);
    if (buffer == NULL) return false;
    bool ok = true, live = source->ops->live;
    for (uint64_t offset = 0; live || offset < source->size; ) {
        int64_t n = vfs_read(source, offset, buffer, 4096);
        if (n == 0 && live) break;
        if (n <= 0 || vfs_write(&target, offset, buffer, n) != n) {
            ok = false;
            break;
        }
        offset += n;
    }
    kfree(buffer);
    return ok;
}

/* Copy a file, or with `recursive` a whole directory, from `from` to `to`. */
static bool copy_path(const char *from, const char *to, bool recursive) {
    struct vfs_node source;
    if (!vfs_find(from, &source)) return false;
    if (!source.is_directory) return copy_file(&source, to);
    if (!recursive) {
        shell_error("cp: %s is a directory (use cp -r)\n", from);
        return true;
    }
    struct vfs_node made;
    if (!vfs_find(to, &made) && !vfs_create(to, true, &made)) return false;
    struct listing l;
    gather(from, &l);
    bool ok = true;
    for (int i = 0; i < l.count; i++) {
        char child_from[PATH_MAX], child_to[PATH_MAX];
        if (!path_resolve(from, l.entries[i].name, child_from) ||
            !path_resolve(to, l.entries[i].name, child_to) ||
            !copy_path(child_from, child_to, true)) ok = false;
    }
    kfree(l.entries);
    return ok;
}

/* Where SOURCE goes for "cp SOURCE DEST" and "mv SOURCE DEST": into DEST
   if DEST is a directory, otherwise DEST itself. */
static bool destination(const char *source, const char *dest, char *out) {
    struct vfs_node node;
    if (vfs_find(dest, &node) && node.is_directory) return path_resolve(dest, base_name(source), out);
    memcpy(out, dest, strlen(dest) + 1);
    return true;
}

static void cmd_cp(int argc, char **argv) {
    bool recursive = argc > 1 && strcmp(argv[1], "-r") == 0;
    int first = recursive ? 2 : 1;
    if (argc - first < 2) {
        shell_usage(argv[0]);
        return;
    }
    char dest[PATH_MAX];
    if (!shell_path(argv[argc - 1], dest)) return;
    for (int i = first; i < argc - 1; i++) {      /* every word but the last is a source */
        char from[PATH_MAX], to[PATH_MAX];
        if (!shell_path(argv[i], from) || !destination(from, dest, to)) continue;
        size_t n = strlen(from);
        if (strcmp(from, to) == 0) {
            shell_error("cp: %s and its copy would be the same file\n", argv[i]);
        } else if (strncmp(to, from, n) == 0 && to[n] == '/') {
            /* "cp -r a a/b" would copy b into itself, again and again. */
            shell_error("cp: cannot copy %s into itself\n", argv[i]);
        } else if (!copy_path(from, to, recursive)) {
            shell_error("cp: could not copy %s\n", argv[i]);
        }
    }
}

static void cmd_mv(int argc, char **argv) {
    bool verbose = false;
    int last = argc - 1;
    if (last > 0 && strcmp(argv[last], "-v") == 0) {   /* mv A B -v */
        verbose = true;
        last--;
    }
    int first = 1;
    if (first < last && strcmp(argv[first], "-v") == 0) {   /* mv -v A B */
        verbose = true;
        first++;
    }
    if (last - first < 1) {
        shell_usage(argv[0]);
        return;
    }
    char dest[PATH_MAX];
    if (!shell_path(argv[last], dest)) return;
    for (int i = first; i < last; i++) {
        char from[PATH_MAX], to[PATH_MAX];
        if (!shell_path(argv[i], from) || !destination(from, dest, to)) continue;
        /* Moving onto an existing file replaces it, as on Unix. */
        struct vfs_node source, target;
        if (vfs_find(from, &source) && vfs_find(to, &target) && !source.is_directory &&
            !target.is_directory && strcmp(from, to) != 0) {
            vfs_remove(to);
        }
        if (!vfs_rename(from, to)) {
            shell_error("mv: could not move %s to %s (missing, or on another file system?)\n",
                        argv[i], argv[last]);
        } else if (verbose) {
            kprintf("renamed '%s' -> '%s'\n", from, to);
        }
    }
}

/* ---- find ---------------------------------------------------------------- */

struct find_options {
    const char *name;                            /* -name PATTERN, or NULL      */
    bool empty;                                  /* -empty                      */
    bool remove;                                 /* -delete: remove, not print  */
};

static void find_in(const char *path, const char *shown, const struct find_options *o,
                    int depth) {
    struct vfs_node node;
    /* Links are not followed, so a link back up the tree cannot loop. */
    if (depth > 16 || shell_stopped() || !vfs_find_link(path, &node)) return;
    struct listing l = { NULL, 0, 0, true };
    if (node.is_directory) gather(path, &l);

    bool fits = true;
    if (o->name && !wildcard_match(o->name, base_name(shown))) fits = false;
    if (o->empty && (node.is_directory ? l.count != 0 : node.size != 0)) fits = false;
    if (fits && !o->remove) kprintf("%s\n", shown);

    for (int i = 0; i < l.count; i++) {
        char child[PATH_MAX], child_shown[PATH_MAX];
        size_t n = strlen(shown);
        if (n + strlen(l.entries[i].name) + 2 > PATH_MAX ||
            !path_resolve(path, l.entries[i].name, child)) continue;
        memcpy(child_shown, shown, n);
        size_t m = n;
        if (n == 0 || shown[n - 1] != '/') child_shown[m++] = '/';
        memcpy(child_shown + m, l.entries[i].name, strlen(l.entries[i].name) + 1);
        find_in(child, child_shown, o, depth + 1);
    }
    kfree(l.entries);
    /* Delete last, after everything inside: a directory whose contents all
       fitted is empty by now. Never the directory the search started in. */
    if (fits && o->remove && depth > 0 && !vfs_remove(path)) {
        shell_error("find: could not delete %s\n", shown);
    }
}

static void cmd_find(int argc, char **argv) {
    struct find_options o = { NULL, false, false };
    const char *start = ".";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-name") == 0 && i + 1 < argc) {
            o.name = argv[++i];
        } else if (strcmp(argv[i], "-empty") == 0) {
            o.empty = true;
        } else if (strcmp(argv[i], "-delete") == 0) {
            o.remove = true;
        } else if (argv[i][0] != '-' && i == 1) {
            start = argv[i];                     /* the directory comes first */
        } else if (argv[i][0] != '-') {
            /* "find . -name file-09*" without quotes: the shell turned the
               pattern into file-090.txt file-091.txt ..., so extra names
               arrive here. Say so, instead of quietly finding nothing. */
            shell_error("find: unexpected %s (put the pattern in quotes: -name \"*.txt\")\n",
                        argv[i]);
            return;
        } else {
            shell_usage(argv[0]);
            return;
        }
    }
    char path[PATH_MAX];
    if (shell_path(start, path)) find_in(path, start, &o, 0);
}

/* ---- Links --------------------------------------------------------------- */

/* ln TARGET LINK makes a hard link: a second name for the same file.
   ln -s TARGET LINK makes a symbolic link: a small file holding the text
   TARGET, which the VFS follows. If LINK is a directory, the new name
   goes inside it, named after TARGET. */
static void cmd_ln(int argc, char **argv) {
    bool symbolic = argc == 4 && strcmp(argv[1], "-s") == 0;
    if (argc != (symbolic ? 4 : 3)) {
        shell_usage(argv[0]);
        return;
    }
    const char *target = argv[symbolic ? 2 : 1], *name = argv[symbolic ? 3 : 2];
    char path[PATH_MAX], where[PATH_MAX];
    struct vfs_node node;
    if (!shell_path(name, path)) return;
    if (vfs_find(path, &node) && node.is_directory) {
        if (!path_resolve(path, base_name(target), where)) return;
    } else {
        memcpy(where, path, strlen(path) + 1);
    }
    if (vfs_find_link(where, &node)) {
        shell_error("ln: %s already exists\n", name);
        return;
    }
    if (symbolic) {
        /* The text is stored as typed: a relative target is followed
           from the directory the link is in, not from here. */
        if (!vfs_symlink(target, where)) shell_error("ln: could not make %s\n", name);
        return;
    }
    char existing[PATH_MAX];
    if (!shell_path(target, existing)) return;
    if (!vfs_find(existing, &node)) {
        shell_error("ln: no such file: %s\n", target);
    } else if (node.is_directory) {
        shell_error("ln: %s is a directory (hard links to directories are not allowed; use ln -s)\n", target);
    } else if (!vfs_link(existing, where)) {
        shell_error("ln: could not link %s (both names must be on the same disk)\n", name);
    }
}

static void cmd_readlink(int argc, char **argv) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 1; i < argc; i++) {
        char path[PATH_MAX], target[PATH_MAX];
        if (!shell_path(argv[i], path)) continue;
        if (vfs_readlink(path, target, sizeof(target)) < 0) {
            shell_error("readlink: %s is not a symbolic link\n", argv[i]);
        } else {
            kprintf("%s\n", target);
        }
    }
}

const struct command file_commands[] = {
    { "pwd",    "pwd",               "show the working directory",               NEEDS_FILES, cmd_pwd },
    { "cd",     "cd [DIR | ~ | .. | -]", "change the working directory",        NEEDS_FILES, cmd_cd },
    { "mounts", "mounts",            "list the mounted file systems",            NEEDS_FILES, cmd_mounts },
    { "ls",     "ls [-alr] [PATH...]",  "list a directory (-a hidden, -l long, -r reverse)", NEEDS_FILES, cmd_ls },
    { "save",   "save FILE TEXT",    "make FILE hold one line, TEXT",            NEEDS_FILES, cmd_save },
    { "append", "append FILE TEXT",  "add a line of TEXT to the end of FILE",    NEEDS_FILES, cmd_append },
    { "touch",  "touch FILE...",     "make empty files, or update their time",   NEEDS_FILES, cmd_touch },
    { "mkdir",  "mkdir DIR...",      "make directories",                         NEEDS_FILES, cmd_mkdir },
    { "rm",     "rm [-rif] PATH...", "remove files (-r directories too, -i ask, -f quiet)", NEEDS_FILES, cmd_rm },
    { "rmdir",  "rmdir DIR...",      "remove empty directories",                 NEEDS_FILES, cmd_rmdir },
    { "cp",     "cp [-r] FROM... TO", "copy files (-r directories too)",         NEEDS_FILES, cmd_cp },
    { "mv",     "mv [-v] FROM... TO", "move or rename files and directories",    NEEDS_FILES, cmd_mv },
    { "find",   "find [DIR] [-name PATTERN] [-empty] [-delete]", "search for files below DIR", NEEDS_FILES, cmd_find },
    { "ln",     "ln [-s] TARGET LINK", "give a file another name (-s symbolic link)", NEEDS_FILES, cmd_ln },
    { "readlink", "readlink LINK...", "show where symbolic links point",        NEEDS_FILES, cmd_readlink },
    { NULL, NULL, NULL, NEEDS_FILES, NULL },
};
