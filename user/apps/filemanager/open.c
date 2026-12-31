#include "filemanager.h"
#include "install.h"

/* Start a program, and do not wait for it: main collects it when it ends. */
static bool start(char *const argv[], const char *dir) {
    pid_t pid = fork();
    if (pid != 0) return pid > 0;
    if (dir && chdir(dir) < 0) _exit(1);
    execv(argv[0], argv);
    _exit(127);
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
    char text[1200];
    if (install_package(ui, path, text, sizeof(text)) != INSTALL_CANCELLED) dialog_message(ui, "Install an app", text);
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

void kind_text(char *out, size_t size, const char *name, const struct stat *st) {
    static const struct { const char *end, *kind; } known[] = {
        { ".txt", "Text file" }, { ".md", "Text file" }, { ".html", "Web page" }, { ".htm", "Web page" }, { ".bmp", "BMP picture" },
        { ".png", "PNG picture" }, { ".wav", "WAV sound" }, { ".conf", "Settings file" }, { ".c", "C source" }, { ".h", "C header" },
        { ".lua", "Lua script" }, { ".sh", "Shell script" }, { APP_PACKAGE, "App package" },
    };
    const char *base = strrchr(name, '/') ? strrchr(name, '/') + 1 : name, *dot = strrchr(base, '.');
    snprintf(out, size, "%s", S_ISDIR(st->st_mode) ? "Folder" : !S_ISREG(st->st_mode) ? "Device" : st->st_mode & 0111 ? "Program" : "File");
    if (!S_ISREG(st->st_mode) || dot == NULL || dot == base || dot[1] == '\0') return;
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strcasecmp(dot, known[i].end) != 0) continue;
        snprintf(out, size, "%s", known[i].kind);
        return;
    }
    if (strlen(dot) > 8) return;
    int n = snprintf(out, size, "%s file", dot + 1);
    for (int i = 0; i < n - 5; i++) out[i] = (char)toupper((unsigned char)out[i]);
}
