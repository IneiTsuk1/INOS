#include "apps.h"
#include "libc.h"

/* `text` without the spaces around it. */
static char *trim(char *text) {
    while (*text && isspace((unsigned char)*text)) text++;
    size_t n = strlen(text);
    while (n > 0 && isspace((unsigned char)text[n - 1])) text[--n] = '\0';
    return text;
}

/* Copy, if all of it fits. */
static bool put(char *out, size_t size, const char *text) {
    return snprintf(out, size, "%s", text) < (int)size;
}

/* ---- Manifests ----------------------------------------------------------------------- */

static const struct permission { const char *name, *words; int allows; } permissions[] = {
    { "files-read", "Read all your files",                        DENY_READ },
    { "files",      "Read, change and delete all your files",     DENY_READ | DENY_WRITE },
    { "network",    "Use the network",                            DENY_NETWORK },
    { "sound",      "Play sound",                                 DENY_SOUND },
    { "programs",   "Start other programs",                       DENY_PROGRAMS },
    { "processes",  "End and slow down other programs",           DENY_PROCESSES },
    { "all",        "Everything that you may do",                 DENY_ALL },
};
#define PERMISSIONS ((int)(sizeof(permissions) / sizeof(permissions[0])))

bool apps_permission(int i, const char **name, const char **words, int *allows) {
    if (i < 0 || i >= PERMISSIONS) return false;
    *name = permissions[i].name;
    *words = permissions[i].words;
    *allows = permissions[i].allows;
    return true;
}

/* The next word of a list with spaces in between; NULL after the last. */
static const char *next_word(const char **list, char *word, size_t size) {
    *list += strspn(*list, " \t");
    size_t n = strcspn(*list, " \t");
    if (n == 0) return NULL;
    snprintf(word, size, "%.*s", (int)n, *list);
    *list += n;
    return word;
}

static bool read_permissions(struct app_info *app) {
    char word[24];
    app->denied = DENY_ALL;
    for (const char *list = app->permissions; next_word(&list, word, sizeof(word)); ) {
        int i = 0;
        while (i < PERMISSIONS && strcmp(word, permissions[i].name) != 0) i++;
        if (i == PERMISSIONS) return false;
        app->denied &= ~permissions[i].allows;
    }
    return true;
}

static bool only(const char *text, const char *others) {
    for (const char *p = text; *p; p++) if (!isalnum((unsigned char)*p) && !strchr(others, *p)) return false;
    return *text != '\0';
}

/* A file of the app's: in its folder, or for those that came with the
   system, anywhere. */
static bool file_in(char *out, size_t size, const char *dir, const char *file) {
    if (file[0] == '/') return strncmp(dir, APPS_DIR "/", strlen(APPS_DIR) + 1) == 0 && put(out, size, file);
    if (strstr(file, "..")) return false;
    return snprintf(out, size, "%s/%s", dir, file) < (int)size;
}

const char *apps_read(const char *dir, struct app_info *out) {
    char line[256], path[192], program[128] = "", icon[128] = "";
    const char *name = strrchr(dir, '/') ? strrchr(dir, '/') + 1 : dir, *problem = NULL;
    memset(out, 0, sizeof(*out));
    if (!only(name, "-_") || !put(out->name, sizeof(out->name), name)) return "the folder's name is not a short name";
    if (!put(out->dir, sizeof(out->dir), dir)) return "the folder's name is too long";
    out->own = strncmp(dir, APPS_DIR "/", strlen(APPS_DIR) + 1) != 0;
    snprintf(path, sizeof(path), "%s/manifest", dir);
    FILE *f = fopen(path, "re");
    if (f == NULL) return "there is no manifest";
    const struct { const char *key; char *to; size_t size; } keys[] = {
        { "name", out->title, sizeof(out->title) }, { "id", out->id, sizeof(out->id) },
        { "version", out->version, sizeof(out->version) }, { "about", out->about, sizeof(out->about) },
        { "program", program, sizeof(program) }, { "icon", icon, sizeof(icon) },
        { "permissions", out->permissions, sizeof(out->permissions) }, { "opens", out->opens, sizeof(out->opens) },
    };
    while (problem == NULL && fgets(line, sizeof(line), f)) {
        char *start = trim(line), *equals = strchr(start, '=');
        if (*start == '\0' || *start == '#') continue;
        if (equals == NULL) {
            problem = "a line of the manifest has no '='";
            break;
        }
        *equals = '\0';
        /* A key we do not know is for a newer system. */
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (strcmp(trim(start), keys[i].key) == 0 && !put(keys[i].to, keys[i].size, trim(equals + 1)))
                problem = "a line of the manifest is too long";
        }
    }
    fclose(f);
    if (problem) return problem;
    if (out->title[0] == '\0') return "the manifest has no name";
    if (out->version[0] == '\0') return "the manifest has no version";
    if (!only(out->id, "-_.") || strchr(out->id, '.') == NULL) return "the manifest has no id such as org.example.app";
    if (!read_permissions(out)) return "it asks for a permission that this system does not know";
    if (program[0] == '\0' || !file_in(out->program, sizeof(out->program), dir, program)) return "the manifest names no program in its folder";
    if (icon[0] && !file_in(out->icon, sizeof(out->icon), dir, icon)) return "its icon is not in its folder";
    if (access(out->program, X_OK) < 0) return "its program is not there, or cannot be run";
    return NULL;
}

int apps_ask(const char *what, const char *on, char *out, size_t size) {
    int ends[2], status;
    size_t used = 0;
    out[0] = '\0';
    if (pipe(ends) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(ends[1], STDOUT_FILENO);
        dup2(ends[1], STDERR_FILENO);
        close(ends[0]);
        close(ends[1]);
        execv("/bin/app", (char *[]){ "app", (char *)what, (char *)on, NULL });
        _exit(127);
    }
    close(ends[1]);
    for (ssize_t n; pid > 0 && used + 1 < size && (n = read(ends[0], out + used, size - 1 - used)) > 0; ) used += (size_t)n;
    out[used] = '\0';
    close(ends[0]);
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

/* ---- What is installed ------------------------------------------------------------------ */

static bool own_dir(char *out, size_t size) {
    const char *home = getenv("HOME");
    return home && home[0] == '/' && snprintf(out, size, "%s/" APPS_OWN_DIR, strcmp(home, "/") ? home : "") < (int)size;
}

bool apps_find(const char *name, struct app_info *out) {
    char dir[128], own[96];
    if (!only(name, "-_")) return false;
    if (snprintf(dir, sizeof(dir), APPS_DIR "/%s", name) < (int)sizeof(dir) && apps_read(dir, out) == NULL) return true;
    return own_dir(own, sizeof(own)) && snprintf(dir, sizeof(dir), "%s/%s", own, name) < (int)sizeof(dir) &&
           apps_read(dir, out) == NULL;
}

static int by_title(const void *a, const void *b) {
    const struct app_info *x = a, *y = b;
    int order = strcasecmp(x->title, y->title);
    return order ? order : strcmp(x->name, y->name);
}

static void add_from(const char *folder, struct app_info **all, int *count) {
    char dir[128];
    DIR *d = opendir(folder);
    int before = *count;
    if (d == NULL) return;
    for (struct dirent *e; (e = readdir(d)) != NULL; ) {
        if (e->d_name[0] == '.' || snprintf(dir, sizeof(dir), "%s/%s", folder, e->d_name) >= (int)sizeof(dir)) continue;
        struct app_info *more = realloc(*all, (size_t)(*count + 1) * sizeof(*more));
        if (more == NULL) break;
        *all = more;
        if (apps_read(dir, &more[*count]) != NULL) continue;
        bool taken = false;
        for (int i = 0; i < before; i++) if (strcmp(more[i].name, more[*count].name) == 0) taken = true;
        if (!taken) ++*count;
    }
    closedir(d);
}

struct app_info *apps_installed(int *count) {
    struct app_info *all = NULL;
    char own[96];
    *count = 0;
    add_from(APPS_DIR, &all, count);
    if (own_dir(own, sizeof(own))) add_from(own, &all, count);
    if (*count > 0) {
        qsort(all, (size_t)*count, sizeof(*all), by_title);
    } else {
        free(all);
        all = NULL;
    }
    return all;
}

/* ---- What opens what ----------------------------------------------------------------------- */

/* Its first bytes look like text: UTF-8 or not, but nothing that only a
   program would write. */
static bool is_text(const char *path) {
    unsigned char bytes[1024];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, bytes, sizeof(bytes));
    close(fd);
    for (ssize_t i = 0; i < n; i++) if (bytes[i] < ' ' && !strchr("\t\n\r\f\b\033", bytes[i])) return false;
    for (ssize_t i = 0; i < n; i++) if (bytes[i] == '\0') return false;
    return n >= 0;
}

static int opens(const struct app_info *app, const char *path, bool folder, int *text) {
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path, *dot = strrchr(name, '.');
    char word[24];
    int best = 0;
    for (const char *list = app->opens; next_word(&list, word, sizeof(word)); ) {
        if (folder) {
            if (strcmp(word, "folder") == 0) return 2;
        } else if (word[0] == '.') {
            if (dot && strcasecmp(dot, word) == 0) return 2;
        } else if (strcmp(word, "text") == 0) {
            if (*text < 0) *text = is_text(path);           /* looked at once for all apps */
            if (*text) best = 1;
        }
    }
    return best;
}

static bool is_folder(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

int apps_opens(const struct app_info *app, const char *path) {
    int text = -1;
    return opens(app, path, is_folder(path), &text);
}

bool apps_for_file(const char *path, struct app_info *out) {
    int count, best = 0, text = -1;
    bool folder = is_folder(path);
    struct app_info *all = apps_installed(&count);
    for (int i = 0; i < count; i++) {
        int how_well = opens(&all[i], path, folder, &text);
        if (how_well <= best) continue;
        best = how_well;
        *out = all[i];
    }
    free(all);
    return best > 0;
}

/* ---- Lists of programs ----------------------------------------------------------------------- */

static void fill(struct app *out, const struct app_info *app) {
    snprintf(out->label, sizeof(out->label), "%s", app->title);
    snprintf(out->command, sizeof(out->command), "/bin/app run %s", app->name);
    snprintf(out->icon, sizeof(out->icon), "%s", app->name);
}

static bool parse(char *line, struct app *out) {
    char *equals = strchr(line, '='), path[64];
    if (line[0] == '#') return false;
    if (equals == NULL) {
        struct app_info app;
        if (!apps_find(trim(line), &app)) return false;
        fill(out, &app);
        return true;
    }
    *equals = '\0';
    char *label = trim(line), *program = trim(equals + 1), *arguments = program + strcspn(program, " \t");
    if (*arguments) *arguments++ = '\0';
    arguments = trim(arguments);
    if (*label == '\0' || *program == '\0') return false;
    if (snprintf(path, sizeof(path), "%s%s", strchr(program, '/') ? "" : "/bin/", program) >= (int)sizeof(path) ||
        !put(out->label, sizeof(out->label), label) ||
        !put(out->icon, sizeof(out->icon), strrchr(path, '/') + 1) ||
        snprintf(out->command, sizeof(out->command), "%s%s%s", path, *arguments ? " " : "", arguments) >=
            (int)sizeof(out->command)) return false;
    return access(path, X_OK) == 0;
}

int apps_load(const char *file, struct app *apps, int most) {
    char line[256];
    int count = 0;
    FILE *f = fopen(file, "re");
    while (f && count < most && fgets(line, sizeof(line), f)) if (parse(line, &apps[count])) count++;
    if (f) fclose(f);
    return count;
}

int apps_add_installed(struct app *apps, int count, int most) {
    int installed, listed = count;
    struct app_info *all = apps_installed(&installed);
    for (int i = 0; i < installed && count < most; i++) {
        bool there = false;
        for (int j = 0; j < listed; j++) if (strcmp(apps[j].icon, all[i].name) == 0) there = true;
        if (!there) fill(&apps[count++], &all[i]);
    }
    free(all);
    return count;
}
