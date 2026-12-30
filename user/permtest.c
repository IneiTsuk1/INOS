/* permtest: users and permissions (item 71). Run as root: it makes a few
   files, then a child becomes the guest user (1000) and checks what it
   may and may not do; then login, su and passwd are run as they would be
   from a terminal, with their input from a pipe. */
#include "libc.h"
#include "sys/mman.h"
#include "account.h"
#include "files.h"

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

/* Did the last call fail with `e`? */
static bool failed_with(int result, int e) {
    return result < 0 && errno == e;
}

/* Run `path` with `args`, feeding it `input`; its output in `out`, its
   exit code returned (-1 if it did not exit). Runs as the caller. */
static int run(const char *path, char *const args[], const char *input, char *out, size_t size) {
    int in[2], output[2];
    if (pipe(in) != 0 || pipe(output) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(output[1], 1);
        dup2(output[1], 2);
        close(in[1]);
        close(output[0]);
        execv(path, args);
        _exit(127);
    }
    close(in[0]);
    close(output[1]);
    write(in[1], input, strlen(input));
    close(in[1]);
    size_t used = 0;
    ssize_t n;
    while (used + 1 < size && (n = read(output[0], out + used, size - 1 - used)) > 0) used += (size_t)n;
    out[used] = '\0';
    close(output[0]);
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

/* The checks the guest user makes, in a child that has become them. */
static int as_guest(void) {
    if (setgid(1000) != 0 || setuid(1000) != 0) return 100;
    check(getuid() == 1000 && geteuid() == 1000 && getgid() == 1000, "became guest (1000)");
    check(failed_with(setuid(0), EPERM), "and cannot become root again");

    check(failed_with(open("/etc/shadow", O_RDONLY), EACCES), "may not read /etc/shadow (0600 root)");
    check(failed_with(access("/etc/shadow", R_OK), EACCES), "access() says so too");
    int fd = open("/etc/passwd", O_RDONLY);
    check(fd >= 0, "may read /etc/passwd (0644)");
    if (fd >= 0) close(fd);
    check(failed_with(open("/etc/passwd", O_WRONLY), EACCES), "but not write it");
    check(failed_with(open("/bin/new", O_WRONLY | O_CREAT, 0644), EACCES), "may not make files in /bin");
    check(failed_with(unlink("/bin/sh"), EACCES), "nor delete /bin/sh");
    check(failed_with(mkdir("/etc/x", 0755), EACCES), "nor make directories in /etc");
    check(failed_with(rename("/etc/passwd", "/home/guest/p"), EACCES), "nor move /etc/passwd away");

    /* A mapping shows the file itself: it may never become writable if the
       descriptor was not. */
    fd = open("/etc/passwd", O_RDONLY);
    void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    check(map != MAP_FAILED && mprotect(map, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
          "nor make a shared mapping of it writable");
    munmap(map, 4096);
    map = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    check(map != MAP_FAILED && mprotect(map, 4096, PROT_READ | PROT_WRITE) == 0, "but a private one it may");
    munmap(map, 4096);
    close(fd);

    umask(022);
    fd = open("/home/guest/mine", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    check(fd >= 0, "may make files in its home");
    struct stat st;
    check(fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == 1000 && st.st_gid == 1000 &&
          (st.st_mode & 07777) == 0644, "a new file is its own, 0666 less the umask: 0644");
    if (fd >= 0) close(fd);
    check(chmod("/home/guest/mine", 0600) == 0, "may chmod its own file");
    check(failed_with(chmod("/etc/passwd", 0666), EPERM), "but not root's");
    check(failed_with(chown("/home/guest/mine", 0, 0), EPERM), "nor give its file away");
    check(chmod("/home/guest/mine", 0) == 0 && failed_with(open("/home/guest/mine", O_RDONLY), EACCES),
          "mode 000: not even the owner may read it");
    check(unlink("/home/guest/mine") == 0, "but may delete it (its directory allows that)");

    check(mkdir("/home/guest/dir", 0700) == 0 && chmod("/home/guest/dir", 0600) == 0 &&
          failed_with(stat("/home/guest/dir/x", &st), EACCES), "no x on a directory: cannot look inside");
    chmod("/home/guest/dir", 0700);
    rmdir("/home/guest/dir");

    fd = open("/tmp/permtest-root", O_WRONLY | O_APPEND);
    check(fd >= 0 && write(fd, "x", 1) == 1, "may write root's 0666 file in /tmp");
    if (fd >= 0) close(fd);
    check(failed_with(unlink("/tmp/permtest-root"), EPERM), "but /tmp is sticky: may not delete it");
    fd = open("/tmp/permtest-guest", O_WRONLY | O_CREAT, 0644);
    check(fd >= 0 && close(fd) == 0 && unlink("/tmp/permtest-guest") == 0, "may delete its own in /tmp");

    check(failed_with(shm_open("/permtest-private", O_RDONLY, 0), EACCES), "may not open root's 0600 shared memory");
    fd = shm_open("/permtest-open", O_RDONLY, 0);
    check(fd >= 0 && failed_with(shm_open("/permtest-open", O_RDWR, 0), EACCES), "may read its 0644, but not write it");
    if (fd >= 0) close(fd);
    check(failed_with(shm_unlink("/permtest-open"), EACCES), "nor take its name away");

    check(failed_with(kill(getppid(), 0), EPERM), "may not signal root's program");
    check(kill(getpid(), 0) == 0, "may signal itself");
    check(failed_with(setpriority(PRIO_PROCESS, 0, -5), EPERM), "may not raise its priority");
    check(failed_with(reboot(RB_AUTOBOOT), EPERM), "may not reboot");

    char out[512];
    char *id_args[] = { "id", NULL };
    check(run("/bin/id", id_args, "", out, sizeof(out)) == 0 && strstr(out, "uid=1000(guest)"),
          "id says uid=1000(guest)");
    char *su_args[] = { "su", "-c", "id -u", NULL };
    check(run("/bin/su", su_args, "wrong\n", out, sizeof(out)) == 1 && strstr(out, "Authentication failure"),
          "su with a wrong password: refused");
    check(run("/bin/su", su_args, "root\n", out, sizeof(out)) == 0 && strcmp(out, "Password: 0\n") == 0,
          "su with root's password: set-user-id root, then root");
    char *passwd_args[] = { "passwd", NULL };
    check(run("/bin/passwd", passwd_args, "guest\nnew-secret\nnew-secret\n", out, sizeof(out)) == 0,
          "passwd changes its own password");
    char *su_guest[] = { "su", "-c", "id -un", "guest", NULL };
    check(run("/bin/su", su_guest, "new-secret\n", out, sizeof(out)) == 0 && strstr(out, "guest"),
          "and the new one works");
    char *passwd_root[] = { "passwd", "root", NULL };
    check(run("/bin/passwd", passwd_root, "x\nx\n", out, sizeof(out)) == 1,
          "but it may not change root's");
    run("/bin/passwd", passwd_args, "new-secret\nguest\nguest\n", out, sizeof(out));   /* back as it was */
    return failed ? 1 : 0;
}

/* adduser, passwd and deluser, with a user that is not there before or after. */
static void people(void) {
    char out[512];
    struct stat st;
    char *add[] = { "adduser", "permtester", "O'Brien, P.", NULL }, *again[] = { "adduser", "Bad:Name", NULL };
    char *odd[] = { "adduser", "permodd", "a:0:0", NULL }, *password[] = { "passwd", "permtester", NULL };
    char *login[] = { "login", "permtester", NULL }, *del[] = { "deluser", "permtester", NULL };
    char *del_all[] = { "deluser", "-r", "permtester", NULL }, *del_root[] = { "deluser", "root", NULL };
    check(account_valid_name("ann_2-b") && !account_valid_name("") && !account_valid_name("2b") && !account_valid_name("Ann") &&
          !account_valid_name("a/b") && !account_valid_name("a:b") && !account_valid_name("a234567890123456789012345678901x"), "which user names there can be");
    check(run("/bin/adduser", again, "", out, sizeof(out)) != 0 && run("/bin/adduser", odd, "", out, sizeof(out)) != 0 && getpwnam("permodd") == NULL,
          "adduser refuses names that would break /etc/passwd");
    check(run("/bin/adduser", add, "", out, sizeof(out)) == 0 && run("/bin/passwd", password, "one\none\n", out, sizeof(out)) == 0 &&
          run("/bin/login", login, "one\nid -un\n", out, sizeof(out)) == 0 && strstr(out, "permtester"), "a new user logs in");
    struct passwd *pw = getpwnam("permtester");
    check(pw && strcmp(pw->pw_gecos, "O'Brien, P.") == 0 && account_is_person(pw->pw_uid) && !account_is_person(0) && !account_is_person(65534),
          "and is a person, which root and nobody are not");
    uid_t id = pw ? pw->pw_uid : 1;
    pid_t busy = fork();
    if (busy == 0) {
        if (setuid(id) != 0) _exit(1);
        for (;;) pause();
    }
    usleep(100000);
    check(run("/bin/deluser", del, "", out, sizeof(out)) == 1 && getpwnam("permtester"), "deluser waits until their programs have ended");
    kill(busy, SIGKILL);
    waitpid(busy, NULL, 0);
    check(run("/bin/deluser", del, "", out, sizeof(out)) == 0 && getpwnam("permtester") == NULL && getgrnam("permtester") == NULL &&
          getpwnam("guest") && getpwnam("nobody"), "then it removes them, and nobody else");
    check(run("/bin/login", login, "one\none\none\none\n", out, sizeof(out)) != 0, "who cannot log in any more");
    check(stat("/home/permtester", &st) != 0 && stat("/home/permtester.old", &st) == 0 && st.st_uid == 0 && (st.st_mode & 07777) == 0700,
          "their files are kept for root");
    files_delete("/home/permtester.old", NULL);
    check(run("/bin/adduser", add, "", out, sizeof(out)) == 0 && run("/bin/deluser", del_all, "", out, sizeof(out)) == 0 &&
          stat("/home/permtester", &st) != 0 && stat("/home/permtester.old", &st) != 0, "or deleted, with -r");
    check(run("/bin/deluser", del_root, "", out, sizeof(out)) == 1 && getpwnam("root"), "root stays");
    check(stat("/etc/shadow", &st) == 0 && (st.st_mode & 07777) == 0600 && stat("/etc/passwd", &st) == 0 && (st.st_mode & 07777) == 0644,
          "and the files keep their modes");
}

int main(void) {
    printf("Users and permissions:\n");
    if (geteuid() != 0) {
        printf("permtest: run it as root\n");
        return 1;
    }
    int fd = open("/tmp/permtest-root", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        fchmod(fd, 0666);
        close(fd);
    }
    int private = shm_open("/permtest-private", O_RDWR | O_CREAT, 0600);
    int open_one = shm_open("/permtest-open", O_RDWR | O_CREAT, 0644);
    pid_t pid = fork();
    if (pid == 0) _exit(as_guest());
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "everything the guest user checked");
    unlink("/tmp/permtest-root");
    check(shm_unlink("/permtest-private") == 0 && shm_unlink("/permtest-open") == 0, "root's shared memory is still there");
    close(private);
    close(open_one);

    char out[512];
    char *login_args[] = { "login", "guest", NULL };
    check(run("/bin/login", login_args, "guest\nid -un; pwd; echo $HOME\n", out, sizeof(out)) == 0 &&
          strstr(out, "guest\n/home/guest\n/home/guest"), "login guest: its shell, as guest, at home");
    check(run("/bin/login", login_args, "wrong\nwrong\nwrong\nwrong\n", out, sizeof(out)) == 1 &&
          strstr(out, "Login incorrect"), "login with a wrong password: refused");
    struct stat st;
    check(stat("/bin/su", &st) == 0 && (st.st_mode & S_ISUID) && st.st_uid == 0,
          "/bin/su is set-user-id root");
    check(stat("/etc/shadow", &st) == 0 && (st.st_mode & 07777) == 0600, "/etc/shadow is 0600");

    people();
    printf("permtest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
