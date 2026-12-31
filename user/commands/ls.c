/* ls [-l] [-a] [-1] [-d] [PATH...]: list directories (sorted), or show
   files. -l gives the type and permissions, links, size, time and where
   a symbolic link points; -a shows names starting with '.'; -d lists a
   directory itself, not what is in it. Names go one to a line. */
#include "libc.h"

/* Names for owners and groups. Most files in a listing have the same
   ones, so the last answer is kept instead of reading /etc/passwd again. */
static const char *user_name(uid_t uid) {
    static char name[16];
    static uid_t last = (uid_t)-1;
    if (uid != last) {
        struct passwd *pw = getpwuid(uid);
        if (pw) snprintf(name, sizeof(name), "%s", pw->pw_name);
        else snprintf(name, sizeof(name), "%u", (unsigned)uid);
        last = uid;
    }
    return name;
}

static const char *group_name(gid_t gid) {
    static char name[16];
    static gid_t last = (gid_t)-1;
    if (gid != last) {
        struct group *gr = getgrgid(gid);
        if (gr) snprintf(name, sizeof(name), "%s", gr->gr_name);
        else snprintf(name, sizeof(name), "%u", (unsigned)gid);
        last = gid;
    }
    return name;
}

static bool long_form, all, directory_itself;

static void print_entry(const char *dir, const char *name) {
    if (!long_form) {
        puts(name);
        return;
    }
    char path[1024];
    if (dir) snprintf(path, sizeof(path), "%s/%s", dir, name);
    else snprintf(path, sizeof(path), "%s", name);
    struct stat st;
    if (lstat(path, &st) < 0) {
        fprintf(stderr, "ls: %s: %s\n", path, strerror(errno));
        return;
    }
    char mode[11] = "----------";
    if (S_ISDIR(st.st_mode)) mode[0] = 'd';
    else if (S_ISLNK(st.st_mode)) mode[0] = 'l';
    else if (S_ISCHR(st.st_mode)) mode[0] = 'c';
    else if (S_ISFIFO(st.st_mode)) mode[0] = 'p';
    const char *letters = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) if (st.st_mode & (0400 >> i)) mode[i + 1] = letters[i];
    struct tm tm;
    time_t when = st.st_mtime;
    char date[32] = "";
    if (gmtime_r(&when, &tm)) strftime(date, sizeof(date), "%Y-%m-%d %H:%M", &tm);
    /* setuid, setgid and sticky show in the x places, as on Unix. */
    if (st.st_mode & S_ISUID) mode[3] = mode[3] == 'x' ? 's' : 'S';
    if (st.st_mode & S_ISGID) mode[6] = mode[6] == 'x' ? 's' : 'S';
    if (st.st_mode & S_ISVTX) mode[9] = mode[9] == 'x' ? 't' : 'T';
    printf("%s %3u %-8s %-8s %10ld %s %s", mode, (unsigned)st.st_nlink,
           user_name(st.st_uid), group_name(st.st_gid),
           (long)st.st_size, date, name);
    if (S_ISLNK(st.st_mode)) {
        char target[1024];
        ssize_t n = readlink(path, target, sizeof(target) - 1);
        if (n >= 0) {
            target[n] = '\0';
            printf(" -> %s", target);
        }
    }
    putchar('\n');
}

static int by_name(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static int list(const char *path, bool title) {
    DIR *d = opendir(path);
    if (d == NULL) {
        fprintf(stderr, "ls: %s: %s\n", path, strerror(errno));
        return 1;
    }
    char **names = NULL;
    size_t count = 0, room = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' && !all) continue;
        if (count == room) {
            room = room ? room * 2 : 64;
            char **bigger = realloc(names, room * sizeof(char *));
            if (bigger == NULL) break;
            names = bigger;
        }
        names[count] = strdup(e->d_name);
        if (names[count]) count++;
    }
    closedir(d);
    qsort(names, count, sizeof(char *), by_name);
    if (title) printf("%s:\n", path);
    for (size_t i = 0; i < count; i++) {
        print_entry(path, names[i]);
        free(names[i]);
    }
    free(names);
    return 0;
}

int main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "la1d")) != -1) {
        if (c == 'l') long_form = true;
        else if (c == 'a') all = true;
        else if (c == 'd') directory_itself = true;
        else if (c != '1') return 2;
    }
    setvbuf(stdout, NULL, isatty(STDOUT_FILENO) ? _IOLBF : _IOFBF, 0);
    if (optind == argc) return directory_itself ? (print_entry(NULL, "."), 0) : list(".", false);
    int result = 0;
    int paths = argc - optind;
    /* Files first, then each directory under its name. */
    for (int i = optind; i < argc; i++) {
        struct stat st;
        if (stat(argv[i], &st) < 0 && lstat(argv[i], &st) < 0) {
            fprintf(stderr, "ls: %s: %s\n", argv[i], strerror(errno));
            result = 1;
        } else if (!S_ISDIR(st.st_mode) || directory_itself) {
            print_entry(NULL, argv[i]);
        }
    }
    bool first = true;
    for (int i = optind; i < argc; i++) {
        struct stat st;
        if (directory_itself || stat(argv[i], &st) < 0 || !S_ISDIR(st.st_mode)) continue;
        if (paths > 1 && !first) putchar('\n');
        first = false;
        result |= list(argv[i], paths > 1);
    }
    return result;
}
