/* moduletest: kernel modules: what loads, what is refused, and who may ask
   (docs/modules.md). The self-test runs it as root. */
#include "libc.h"
#include "sys/sysinfo.h"

#define GOOD   "/lib/modules/uuid.ko"
#define TESTS  "/tests/modules/"
#define COPY   "/tmp/moduletest.ko"
#define GUEST  1000
#define ROUNDS 30
#define DRIVER_ROUNDS 40
#define TRAILER 16                      /* struct modsig_trailer */
#define SIGNATURE 384                   /* RSA-3072 */

static int failed;
static unsigned char module[1 << 20];
static size_t size;

static void check(const char *what, bool ok) {
    printf("  %s %s\n", ok ? "ok    " : "FAILED", what);
    failed += !ok;
}

static bool fails(int result, int error) {
    return result == -1 && errno == error;
}

static bool loaded(const char *name) {
    char line[160];
    bool found = false;
    FILE *f = fopen("/proc/modules", "r");
    while (f && fgets(line, sizeof(line), f)) {
        found = found || (strncmp(line, name, strlen(name)) == 0 && line[strlen(name)] == ' ');
    }
    if (f) fclose(f);
    return found;
}

static bool read_module(const char *path) {
    int fd = open(path, O_RDONLY);
    ssize_t n;
    size = 0;
    while (fd >= 0 && (n = read(fd, module + size, sizeof(module) - size)) > 0) size += (size_t)n;
    if (fd >= 0) close(fd);
    return size > SIGNATURE + TRAILER;
}

/* Load the first `length` bytes of module[] as a file of its own. */
static int load_copy(size_t length) {
    int fd = open(COPY, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    for (size_t done = 0; done < length;) {
        ssize_t n = write(fd, module + done, length - done);
        if (n <= 0) {
            close(fd);
            return 0;                   /* a failure: nobody expects success */
        }
        done += (size_t)n;
    }
    close(fd);
    return module_load(COPY);
}

static bool refused_with_a_change_at(size_t at) {
    module[at] ^= 1;
    bool ok = fails(load_copy(size), EKEYREJECTED);
    module[at] ^= 1;
    return ok;
}

static bool read_uuid(int fd, char out[37]) {
    if (lseek(fd, 0, SEEK_SET) != 0 || read(fd, out, 37) != 37 || out[36] != '\n') return false;
    for (int i = 0; i < 36; i++) {
        bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? out[i] != '-' : !isxdigit((unsigned char)out[i])) return false;
    }
    return out[14] == '4';
}

/* In a child, as guest or as root without some rights: may it do this? */
static bool may_not(bool guest) {
    int status;
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        if (guest && (setgid(GUEST) < 0 || setuid(GUEST) < 0)) _exit(1);
        if (!guest) deny(DENY_NETWORK, 0);
        _exit(fails(module_load(GOOD), EPERM) && fails(module_unload("uuid"), EPERM) ? 0 : 1);
    }
    return pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static unsigned long free_memory(void) {
    struct sysinfo s;
    return sysinfo(&s) == 0 ? s.freeram * (s.mem_unit ? s.mem_unit : 1) : 0;
}

int main(void) {
    char first[37], second[37];
    if (loaded("uuid")) module_unload("uuid");          /* /etc/modules may have it */

    printf("moduletest: a signed module\n");
    check("it loads", module_load(GOOD) == 0);
    check("/proc/modules lists it", loaded("uuid"));
    int fd = open("/dev/uuid", O_RDONLY);
    check("/dev/uuid gives UUIDs", read_uuid(fd, first) && read_uuid(fd, second));
    check("and never the same", memcmp(first, second, 36) != 0);
    check("not twice: EEXIST", fails(module_load(GOOD), EEXIST));
    lseek(fd, 0, SEEK_SET);
    check("it goes, also while its device is open", module_unload("uuid") == 0 && !loaded("uuid"));
    check("the open device gives an error", fails((int)read(fd, first, 37), EIO));
    check("/dev/uuid is gone", access("/dev/uuid", F_OK) == -1);
    check("nor can it go twice: ENOENT", fails(module_unload("uuid"), ENOENT));
    check("once more, and the old descriptor stays dead",
          module_load(GOOD) == 0 && fails((int)read(fd, first, 37), EIO));
    close(fd);

    printf("moduletest: who may\n");
    check("a user may not", may_not(true));
    check("nor root with fewer rights", may_not(false));
    module_unload("uuid");

    printf("moduletest: a changed module\n");
    check("(reading it)", read_module(GOOD));
    size_t elf = size - SIGNATURE - TRAILER;
    check("an exact copy loads", load_copy(size) == 0 && module_unload("uuid") == 0);
    check("not signed", fails(load_copy(elf), EKEYREJECTED));
    check("cut short", fails(load_copy(size - 1), EKEYREJECTED) && fails(load_copy(100), EKEYREJECTED));
    check("empty", fails(load_copy(0), EKEYREJECTED));
    check("one bit in its first byte", refused_with_a_change_at(0));
    check("in its code", refused_with_a_change_at(200));
    check("in its last byte", refused_with_a_change_at(elf - 1));
    check("in the signature's first and last byte",
          refused_with_a_change_at(elf) && refused_with_a_change_at(size - TRAILER - 1));
    check("in the trailer", refused_with_a_change_at(size - TRAILER) &&
          refused_with_a_change_at(size - TRAILER + 8) && refused_with_a_change_at(size - 1));
    unsigned char signature[SIGNATURE];
    memcpy(signature, module + elf, SIGNATURE);
    check("another module's signature",
          read_module(TESTS "parts.ko") &&
          memcpy(module + size - TRAILER - SIGNATURE, signature, SIGNATURE) != NULL &&
          fails(load_copy(size), EKEYREJECTED));
    unlink(COPY);
    check("signed with another key", fails(module_load(TESTS "otherkey.ko"), EKEYREJECTED));

    printf("moduletest: signed, but not right\n");
    check("for another kernel", fails(module_load(TESTS "badabi.ko"), ENOEXEC));
    check("it needs what the kernel does not offer", fails(module_load(TESTS "nosymbol.ko"), ENOEXEC));
    check("its init fails", fails(module_load(TESTS "failinit.ko"), EEXIST) && !loaded("failinit"));
    check("no such file, and a directory",
          fails(module_load("/nosuch.ko"), ENOENT) && fails(module_load("/lib/modules"), EISDIR));
    check("a bad pointer", fails(module_load((const char *)8), EFAULT));

    printf("moduletest: memory\n");
    bool ok = true;
    unsigned long before = free_memory();
    for (int i = 0; i < ROUNDS; i++) {
        ok = ok && module_load(GOOD) == 0 && module_unload("uuid") == 0;
        ok = ok && fails(module_load(TESTS "failinit.ko"), EEXIST);
    }
    unsigned long after = free_memory();
    check("load and unload, many times", ok);
    check("nothing is lost", after + 256 * 1024 >= before);

    before = free_memory();
    ok = true;
    for (int i = 0; i < DRIVER_ROUNDS; i++) {
        ok = ok && module_load(TESTS "edudriver.ko") == 0 && module_unload("edudriver") == 0;
    }
    after = free_memory();
    check("a driver, many times", ok);                  /* more often than there are vectors */
    check("nothing is lost", after + 256 * 1024 >= before);

    if (!loaded("parts")) check("data, zeros, constants and pointers", module_load(TESTS "parts.ko") == 0);
    check("a module without exit stays: EBUSY", fails(module_unload("parts"), EBUSY) && loaded("parts"));
    check("and /dev/uuid is back", module_load(GOOD) == 0);

    printf("moduletest: %s\n", failed ? "FAILED" : "all passed");
    return failed != 0;
}
