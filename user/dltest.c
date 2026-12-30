/* Shared libraries: this program has a dynamic linker (user/ld), and so shows what
   it does at the start and with dlopen. The libraries are in tests/shared. */
#include "libc.h"
#include <dlfcn.h>
#include <elf.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include "inos/abi.h"

#define LIB "/tests/lib/"

static int failures;

static void check(const char *what, bool ok) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) failures++;
}

/* Not in a library: libraries that ask for the name get this one. */
const char *who_is_it(void) {
    return "the program";
}

static bool error_has(const char *text) {
    const char *error = dlerror();
    if (error == NULL || strstr(error, text) == NULL) {
        printf("       dlerror: %s\n", error ? error : "(nothing)");
        return false;
    }
    return true;
}

static void test_start(void) {
    check("a program that uses the shared C library runs", true);
    check("a function of the library has one address, however one asks",
          dlsym(RTLD_DEFAULT, "printf") == (void *)printf && dlsym(NULL, "nothing_like_this") == NULL &&
          error_has("nothing_like_this"));
    void *self = dlopen(NULL, RTLD_NOW);
    check("dlopen(NULL) is the program and its libraries",
          self && dlsym(self, "strlen") == (void *)strlen && dlclose(self) == 0);
    check("RTLD_NEXT passes over the caller's own", dlsym(RTLD_NEXT, "main") == NULL && dlsym(RTLD_NEXT, "puts") == (void *)puts);
}

static void test_open(void) {
    void *first = dlopen(LIB "first.so", RTLD_NOW);
    if (first == NULL) printf("       %s\n", dlerror());
    check("dlopen loads a library, and the one that it needs", first != NULL);
    if (first == NULL) return;
    check("constructors: those of what it needs first", strcmp(getenv("DLTEST_ORDER") ?: "", "second first") == 0);
    int (*number)(void) = dlsym(first, "first_number");
    const char *(*text)(void) = dlsym(first, "first_text");
    if (number == NULL) return check("dlsym finds a function in it", false);
    check("its functions reach the other's variables, and .bss is zero", number() == 42);
    check("pointers in data are right", text && strcmp(text(), "from the second") == 0);
    const char *(*asks)(void) = dlsym(first, "first_asks");
    check("a name that the program has too is the program's", asks && strcmp(asks(), "the program") == 0);
    int (*fails)(void) = dlsym(first, "first_error");
    errno = 0;
    check("one errno for all", fails && fails() == ENOENT && errno == ENOENT);
    char *(*allocates)(const char *) = dlsym(first, "first_allocates");
    char *copy = allocates ? allocates("hello") : NULL;
    check("one heap for all", copy && strcmp(copy, "hello") == 0);
    free(copy);
    check("the same file again is the same library", dlopen(LIB "../lib/first.so", RTLD_LAZY) == first);
    check("dlclose, as often as it was opened, and no more",
          dlclose(first) == 0 && dlclose(first) == 0 && dlclose(first) == -1 && error_has("not a library that is open"));
    check("it stays: its code can still run", number() == 42);

    check("what only it can see is no part of the program", dlsym(RTLD_DEFAULT, "first_number") == NULL);
    dlopen(LIB "first.so", RTLD_NOW | RTLD_GLOBAL);
    check("until RTLD_GLOBAL", dlsym(RTLD_DEFAULT, "first_number") == (void *)number);
    check("RTLD_NOLOAD finds what is there, and only that",
          dlopen("second.so", RTLD_NOW | RTLD_NOLOAD) != NULL && dlopen("other.so", RTLD_NOW | RTLD_NOLOAD) == NULL);
}

/* Write to memory that must not be written: does it end the child? */
static bool writing_ends(void *address) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        *(volatile long *)address = 0;
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV;
}

static void test_protection(void) {
    void *first = dlopen(LIB "first.so", RTLD_NOW);
    int *const *(*pointer)(void) = first ? dlsym(first, "first_pointer") : NULL;
    check("constants with addresses are only read once they are right", pointer && writing_ends((void *)pointer()));
    check("nor can a library's code be written", pointer && writing_ends((void *)pointer));
}

/* Never into a file that is there: a library could be running from it. */
static void make_file(const char *path, const void *data, size_t size) {
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0755);
    write(fd, data, size);
    close(fd);
}

static void test_bad(void) {
    check("no such library", dlopen("no-such.so", RTLD_NOW) == NULL && error_has("no-such.so"));
    check("dlerror tells once", dlerror() == NULL);
    check("no such file", dlopen("/tmp/no-such.so", RTLD_NOW) == NULL && error_has("not found"));
    check("a folder", dlopen("/tests", RTLD_NOW) == NULL && error_has("not a file"));
    check("a text", dlopen("/etc/passwd", RTLD_NOW) == NULL && error_has("not a shared library"));
    check("a flag is missing", dlopen(LIB "first.so", 0) == NULL && error_has("RTLD_NOW"));
    check("a symbol that nobody has", dlopen(LIB "broken.so", RTLD_NOW) == NULL && error_has("nobody_has_this_function"));
    check("and it is gone again: the same the second time",
          dlopen("broken.so", RTLD_NOW | RTLD_NOLOAD) == NULL && dlopen(LIB "broken.so", RTLD_NOW) == NULL);

    /* A library with one thing wrong in its headers after another: an error, never a crash. */
    static uint8_t file[256 * 1024];
    int fd = open(LIB "second.so", O_RDONLY);
    ssize_t size = read(fd, file, sizeof(file));
    close(fd);
    struct elf_header *h = (struct elf_header *)file;
    struct elf_program_header *p = (struct elf_program_header *)(file + sizeof(*h));
    while (p->type != PT_LOAD || (p->flags & PF_X) == 0) p++;      /* its code, the second piece */
    bool refused = size > 4096;
    make_file("/tmp/short.so", file, 100);
    refused &= dlopen("/tmp/short.so", RTLD_NOW) == NULL;
    for (int i = 0; i < 7; i++) {
        struct elf_header old_header = *h;
        struct elf_program_header old = *p;
        if (i == 0) h->machine = 3;
        if (i == 1) h->phnum = 5000;
        if (i == 2) p->memsz = 1ull << 60;
        if (i == 3) p->offset = 1ull << 40;
        if (i == 4) p->vaddr = 0;
        if (i == 5) p->flags = PF_R | PF_W | PF_X;
        if (i == 6) p->offset += 8;
        make_file("/tmp/bad.so", file, (size_t)size);
        if (dlopen("/tmp/bad.so", RTLD_NOW)) {
            printf("       number %d was loaded\n", i);
            refused = false;
        }
        unlink("/tmp/bad.so");
        *h = old_header;
        *p = old;
    }
    check("broken headers are refused", refused);
    unlink("/tmp/short.so");
}

/* Output of a command, with its exit status. */
static int run(const char *command, char *out, size_t size) {
    FILE *f = popen(command, "r");
    size_t n = f ? fread(out, 1, size - 1, f) : 0;
    out[n] = '\0';
    int status = f ? pclose(f) : -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* A copy of this program with other bytes for the names of its libraries. */
static void test_programs(void) {
    static char out[1024];
    check("destructors run at the end, in the opposite order, after atexit",
          run("DLTEST_GOODBYE=1 /bin/dltest goodbye", out, sizeof(out)) == 0 &&
          strcmp(out, "atexit\nfirst ends\nsecond ends\n") == 0);

    static uint8_t file[1024 * 1024];
    int fd = open("/bin/dltest", O_RDONLY);
    ssize_t size = read(fd, file, sizeof(file));
    close(fd);
    bool found = false;
    for (ssize_t i = 0; i + 12 < size && !found; i++) {
        found = file[i] == 'l' && memcmp(file + i, "libinos.so", 11) == 0 && i > 4096 / 8;
        if (found) memcpy(file + i, "libsoni", 7);
    }
    make_file("/tmp/dltest-lost", file, (size_t)size);
    int code = run("/tmp/dltest-lost 2>&1", out, sizeof(out));
    check("a program without its library says which one, and ends with 127",
          found && code == 127 && strstr(out, "libsoni.so") != NULL);
    symlink("/lib/libinos.so", "/tmp/libsoni.so");
    check("LD_LIBRARY_PATH is another place to look",
          run("LD_LIBRARY_PATH=/nowhere:/tmp /tmp/dltest-lost goodbye", out, sizeof(out)) == 0 && strcmp(out, "atexit\n") == 0);
    /* As a set-user-id program it must not believe its environment. */
    chown("/tmp/dltest-lost", 0, 0);
    chmod("/tmp/dltest-lost", 04755);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        if (setgid(1000) || setuid(1000)) _exit(2);
        setenv("LD_LIBRARY_PATH", "/tmp", 1);
        close(2);
        open("/dev/null", O_WRONLY);
        execl("/tmp/dltest-lost", "dltest-lost", "goodbye", NULL);
        _exit(1);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check("but not for a set-user-id program", WIFEXITED(status) && WEXITSTATUS(status) == 127);
    unlink("/tmp/libsoni.so");
    unlink("/tmp/dltest-lost");

    /* The kernel's part: who names a dynamic linker that is none. */
    static const char *const names[] = { "/lib/ld-inxs.so", "/etc/passwd", "/bin", "/lib/libinos.so", "relative.so" };
    const struct elf_header *h = (const struct elf_header *)file;
    const struct elf_program_header *p = (const struct elf_program_header *)(file + h->phoff);
    char *name = NULL;
    for (int i = 0; i < h->phnum; i++) if (p[i].type == 3) name = (char *)file + p[i].offset;
    bool refused = name != NULL;
    for (size_t i = 0; name && i < sizeof(names) / sizeof(names[0]); i++) {
        memset(name, 0, 16);
        strcpy(name, names[i]);
        make_file("/tmp/dltest-bad", file, (size_t)size);
        code = run("/tmp/dltest-bad goodbye >/dev/null 2>&1", out, sizeof(out));
        if (code == 0) printf("       %s was believed\n", names[i]);
        refused &= code != 0;
    }
    check("a wrong name for the dynamic linker is refused", refused);
    unlink("/tmp/dltest-bad");
    check("the dynamic linker alone explains itself", run("/lib/ld-inos.so 2>&1", out, sizeof(out)) == 127 && strstr(out, "dynamic linker"));
}

static void *opens(void *arg) {
    (void)arg;
    long good = 0;
    for (int i = 0; i < 200; i++) {
        void *l = dlopen(i % 2 ? LIB "first.so" : LIB "broken.so", RTLD_NOW);
        good += (l != NULL) == (i % 2 != 0) && (l == NULL || (dlsym(l, "first_number") && dlclose(l) == 0));
    }
    return (void *)good;
}

static void test_threads(void) {
    pthread_t threads[4];
    long good = 0;
    for (int i = 0; i < 4; i++) pthread_create(&threads[i], NULL, opens, NULL);
    for (int i = 0; i < 4; i++) {
        void *result;
        pthread_join(threads[i], &result);
        good += (long)result;
    }
    check("four threads open and close at once", good == 800);
}

static void says_goodbye(void) {
    printf("atexit\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "goodbye") == 0) {
        atexit(says_goodbye);
        if (getenv("DLTEST_GOODBYE") && dlopen(LIB "first.so", RTLD_NOW) == NULL) return 1;
        return 0;
    }
    printf("dltest: shared libraries\n");
    test_start();
    test_open();
    test_protection();
    test_bad();
    test_threads();
    test_programs();
    printf("dltest: %d failed\n", failures);
    return failures != 0;
}
