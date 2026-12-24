#include "filemanager.h"

/* Start a program, and do not wait for it: main collects it when it ends. */
static bool start(char *const argv[], const char *dir) {
    pid_t pid = fork();
    if (pid != 0) return pid > 0;
    if (dir && chdir(dir) < 0) _exit(1);
    execv(argv[0], argv);
    _exit(127);
}

/* Run a program and wait. What it printed goes in `out`; its exit code, or -1. */
static int run(char *const argv[], char *out, size_t size) {
    int ends[2], status;
    size_t used = 0;
    if (pipe(ends) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(ends[1], STDOUT_FILENO);
        dup2(ends[1], STDERR_FILENO);
        close(ends[0]);
        close(ends[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(ends[1]);
    for (ssize_t n; pid > 0 && used + 1 < size && (n = read(ends[0], out + used, size - 1 - used)) > 0; ) used += (size_t)n;
    out[used] = '\0';
    close(ends[0]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

void open_with(const char *app, const char *path) {
    start((char *[]){ "/bin/app", "run", (char *)app, (char *)path, NULL }, NULL);
}

void open_terminal(const char *dir) {
    start((char *[]){ "/bin/terminal", NULL }, dir);
}

void open_window(const char *dir) {
    open_with("filemanager", dir);
}

static bool ends_with(const char *path, const char *end) {
    size_t n = strlen(path), m = strlen(end);
    return n > m && strcasecmp(path + n - m, end) == 0;
}

/* A package: say what it is and what it may do, and install it. */
static void offer_to_install(struct ui *ui, const char *path) {
    char text[1200], question[1400];
    if (run((char *[]){ "/bin/app", "info", (char *)path, NULL }, text, sizeof(text)) != 0) {
        dialog_message(ui, "Not a package", text);
        return;
    }
    snprintf(question, sizeof(question), "%s\nInstall it %s?", text, geteuid() == 0 ? "for everyone" : "for yourself");
    if (!dialog_confirm(ui, "Install an app", question, "Install")) return;
    run((char *[]){ "/bin/app", "install", (char *)path, NULL }, text, sizeof(text));
    dialog_message(ui, "Install an app", text);
}

static bool is_program(const char *path) {
    char magic[4] = "";
    int fd = access(path, X_OK) == 0 ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) return false;
    bool elf = read(fd, magic, 4) == 4 && memcmp(magic, "\177ELF", 4) == 0;
    close(fd);
    return elf;
}

void open_path(struct ui *ui, const char *path) {
    struct app_info app;
    char question[400];
    const char *name = strrchr(path, '/') + 1;
    if (access(path, R_OK) < 0) {
        dialog_message(ui, "Not opened", strerror(errno));
    } else if (ends_with(path, APP_PACKAGE)) {
        offer_to_install(ui, path);
    } else if (is_program(path)) {
        snprintf(question, sizeof(question), "\"%.250s\" is a program. Run it in a terminal?", name);
        if (dialog_confirm(ui, "Run a program", question, "Run")) {
            start((char *[]){ "/bin/terminal", "/bin/sh", "-c", "\"$0\"; echo; echo Press Enter to close this window.; read x",
                              (char *)path, NULL }, NULL);
        }
    } else if (apps_for_file(path, &app)) {
        open_with(app.name, path);
    } else {
        snprintf(question, sizeof(question), "No app opens \"%.250s\".", name);
        dialog_message(ui, "Not opened", question);
    }
}

void size_text(char *out, size_t size, uint64_t bytes) {
    static const char *const units[] = { "KB", "MB", "GB", "TB" };
    if (bytes < 1000) {
        snprintf(out, size, "%d byte%s", (int)bytes, bytes == 1 ? "" : "s");
        return;
    }
    double value = (double)bytes / 1000;
    int unit = 0;
    while (value >= 999.5 && unit < 3) {
        value /= 1000;
        unit++;
    }
    snprintf(out, size, value < 9.95 ? "%.1f %s" : "%.0f %s", value, units[unit]);
}
