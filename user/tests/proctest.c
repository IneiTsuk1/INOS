/* proctest: checks the process and file system calls (spawn, wait, exec,
   pipe, dup, lseek, stat, readdir, mkdir, chdir, unlink, rmdir). Prints what it
   checks; exits with 0 if everything worked, else with the number of
   failures. "run proctest" in the self-test.

   It also runs itself as a child: "proctest exit N" just exits with N,
   "proctest exec N" becomes "proctest exit N" through exec, and
   "proctest echo" copies its input to its output with a prefix. */
#include "libc.h"

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-44s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static int run_child(const char *arguments) {
    int id = spawn_simple("proctest", arguments);
    int code = -1;
    if (id < 0 || wait_code(id, &code) != id) return -1;
    return code;
}

static void test_processes(void) {
    printf("Processes:\n");
    check(run_child("exit 7") == 7, "spawn + wait gives the exit code");
    check(run_child("exec 9") == 9, "exec replaces the program (code 9)");
    check(spawn_simple("no-such-program", "") < 0, "spawn of a missing program fails");
    int code;
    check(wait_code(-1, &code) < 0, "wait with no children fails");

    /* Three children at once, collected in any order. */
    int ids[3], seen = 0;
    for (int i = 0; i < 3; i++) {
        char arguments[16];
        snprintf(arguments, sizeof(arguments), "exit %d", 20 + i);
        ids[i] = spawn_simple("proctest", arguments);
    }
    for (int i = 0; i < 3; i++) {
        int id = wait_code(-1, &code);
        for (int k = 0; k < 3; k++) {
            if (id == ids[k] && code == 20 + k) seen |= 1 << k;
        }
    }
    check(seen == 7, "wait_code(-1) collects three children");

    /* A crash is reported as 139, like a shell's SIGSEGV. */
    int id = spawn_simple("crash", "");
    check(id >= 0 && wait_code(id, &code) == id && code == 139, "a crashed child reports 139");
}

static void test_pipes(void) {
    printf("Pipes:\n");
    int fds[2];
    check(pipe(fds) == 0, "pipe");
    check(write_file(fds[1], "hello", 5) == 5, "write into a pipe");
    char buffer[64] = {0};
    check(read(fds[0], buffer, sizeof(buffer)) == 5 && memcmp(buffer, "hello", 5) == 0,
          "read it back");
    close(fds[1]);
    check(read(fds[0], buffer, sizeof(buffer)) == 0, "end of file once the writer closes");
    close(fds[0]);

    /* parent -> upper -> parent: "abc" comes back as "ABC". */
    int to_child[2], from_child[2];
    pipe(to_child);
    pipe(from_child);
    struct spawn_request r = { "upper", "", { to_child[0], from_child[1], -1 }, 0 };
    int id = spawn(&r);
    check(id >= 0, "spawn upper with pipes for stdin and stdout");
    close(to_child[0]);              /* the child has its own copies now */
    close(from_child[1]);
    write_file(to_child[1], "abc, pipes!\n", 12);
    close(to_child[1]);              /* upper sees the end of its input */
    int64_t total = 0, n;
    while ((n = read(from_child[0], buffer + total, sizeof(buffer) - 1 - total)) > 0) total += n;
    buffer[total] = '\0';
    close(from_child[0]);
    int code = -1;
    check(wait_code(id, &code) == id && code == 0, "upper ends with 0");
    check(strcmp(buffer, "ABC, PIPES!\n") == 0, "and its output came through the pipe");

    /* A big write: more than the pipe holds, so the writer must wait. */
    pipe(to_child);
    pipe(from_child);
    struct spawn_request echo = { "proctest", "echo", { to_child[0], from_child[1], -1 }, 0 };
    id = spawn(&echo);
    close(to_child[0]);
    close(from_child[1]);
    static char big[20000];
    for (int i = 0; i < (int)sizeof(big); i++) big[i] = 'a' + i % 26;
    /* Write in pieces and read back as we go, so neither side blocks for good. */
    int64_t sent = 0, received = 0;
    bool same = true;
    static char back[20000];
    while (sent < (int64_t)sizeof(big)) {
        int64_t w = write_file(to_child[1], big + sent, sizeof(big) - sent < 3000 ? sizeof(big) - sent : 3000);
        if (w <= 0) break;
        sent += w;
        while (received < sent) {               /* everything sent so far comes back */
            int64_t r2 = read(from_child[0], back + received, sizeof(back) - received);
            if (r2 <= 0) break;
            received += r2;
        }
    }
    close(to_child[1]);
    while ((n = read(from_child[0], back + received, sizeof(back) - received)) > 0) received += n;
    close(from_child[0]);
    same = received == (int64_t)sizeof(big) && memcmp(big, back, sizeof(big)) == 0;
    check(wait_code(id, &code) == id && code == 0, "a child copying 20000 bytes ends");
    check(same, "all 20000 bytes came back in order");
}

static void test_files(void) {
    printf("Files:\n");
    char cwd[128];
    getcwd(cwd, sizeof(cwd));
    unlink("/home/ptest/data.txt");
    rmdir("/home/ptest");
    check(mkdir("/home/ptest", 0755) == 0, "mkdir /home/ptest");
    check(chdir("/home/ptest") == 0, "chdir into it");
    char here[128];
    check(getcwd(here, sizeof(here)) != NULL && strcmp(here, "/home/ptest") == 0, "getcwd");
    int f = open("data.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);       /* relative to the new directory */
    check(f >= 0, "create a file by a relative path");
    write_file(f, "0123456789", 10);
    close(f);

    struct stat st;
    check(stat("data.txt", &st) == 0 && st.st_size == 10 && S_ISREG(st.st_mode), "stat: 10 bytes");
    f = open("data.txt", O_RDONLY);
    check(fstat(f, &st) == 0 && st.st_size == 10, "fstat");
    char c[4] = {0};
    check(lseek(f, 7, SEEK_SET) == 7 && read(f, c, 1) == 1 && c[0] == '7', "seek from the start");
    check(lseek(f, -3, SEEK_END) == 7 && read(f, c, 2) == 2 && c[0] == '7', "seek from the end");
    check(lseek(f, -5, SEEK_CUR) == 4 && read(f, c, 1) == 1 && c[0] == '4', "seek from here");
    int g = dup(f);
    check(g >= 0 && read(g, c, 1) == 1 && c[0] == '5', "dup shares the offset");
    close(g);
    close(f);

    bool found = false;
    DIR *d = opendir(".");
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, "data.txt") == 0 && e->d_type == DT_REG) found = true;
    }
    if (d) closedir(d);
    check(found, "readdir lists data.txt");
    check(opendir("data.txt") == NULL && errno == ENOTDIR, "opendir of a file fails (ENOTDIR)");

    /* dup2: standard output into the file, then back. */
    f = open("out.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int saved = dup(STDOUT);
    dup2(f, STDOUT);
    printf("redirected\n");
    dup2(saved, STDOUT);
    close(saved);
    close(f);
    check(stat("out.txt", &st) == 0 && st.st_size == 11, "dup2 sends printf to a file");

    check(unlink("data.txt") == 0 && unlink("out.txt") == 0, "unlink both files");
    check(stat("data.txt", &st) < 0, "it is gone");
    chdir("/");
    check(unlink("/home/ptest") < 0 && errno == EISDIR, "unlink refuses a directory");
    check(rmdir("/home/ptest") == 0, "rmdir removes the empty directory");
    chdir(cwd);
}

/* A file in /proc is made when it is read: all of it is there, also when it
   grew or shrank since it was opened. */
static void test_proc(void) {
    static char text[65536];
    char last[32];
    int fds[2], ids[3], status, found = 0;
    printf("Files in /proc:\n");
    int fd = open("/proc/tasks", O_RDONLY);
    if (fd < 0 || pipe(fds) < 0) {
        check(false, "open /proc/tasks");
        return;
    }
    for (int i = 0; i < 3; i++) {               /* three lines more than when it was opened */
        ids[i] = fork();
        if (ids[i] == 0) {
            char c;
            close(fds[1]);
            read(fds[0], &c, 1);                /* until we close our end */
            _exit(0);
        }
    }
    int more = open("/proc/tasks", O_RDONLY);
    ssize_t n = read(fd, text, sizeof(text) - 1);
    text[n > 0 ? n : 0] = '\0';
    for (int i = 0; i < 3; i++) {
        snprintf(last, sizeof(last), "\n%d ", ids[i]);
        found += strstr(text, last) != NULL;
    }
    check(found == 3 && text[n - 1] == '\n', "it grew: all of it is read");
    close(fds[1]);
    close(fds[0]);
    for (int i = 0; i < 3; i++) waitpid(ids[i], &status, 0);
    ssize_t less = read(more, text, sizeof(text) - 1);
    check(less > 0 && less < n && text[less - 1] == '\n', "it shrank: no more than there is");
    close(fd);
    close(more);
}

int main(void) {
    char arguments[64];
    args(arguments, sizeof(arguments));
    if (strncmp(arguments, "exit ", 5) == 0) return atoi(arguments + 5);
    if (strncmp(arguments, "exec ", 5) == 0) {
        execl("/bin/proctest", "proctest", "exit", arguments + 5, (char *)NULL);
        return 100;                             /* exec failed */
    }
    if (strcmp(arguments, "echo") == 0) {
        char buffer[512];
        int64_t n;
        while ((n = read(STDIN, buffer, sizeof(buffer))) > 0) {
            if (write_file(STDOUT, buffer, n) != n) return 1;
        }
        return 0;
    }
    test_processes();
    test_pipes();
    test_files();
    test_proc();
    printf("proctest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
