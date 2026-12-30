#include "apps.h"
#include "libc.h"
#include "settings.h"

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
#define PERMISSION(name, allows, words) { name, words, allows },
    APP_PERMISSIONS(PERMISSION)
#undef PERMISSION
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

const char *apps_take(struct app_info *app, const char *key, const char *value) {
    const struct { const char *key; char *to; size_t size; } keys[] = {
        { "name", app->title, sizeof(app->title) }, { "id", app->id, sizeof(app->id) },
        { "version", app->version, sizeof(app->version) }, { "about", app->about, sizeof(app->about) },
        { "permissions", app->permissions, sizeof(app->permissions) }, { "opens", app->opens, sizeof(app->opens) },
        { "needs", app->needs, sizeof(app->needs) },
    };
    /* A key we do not know is for a newer system. */
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (strcmp(key, keys[i].key) == 0 && !put(keys[i].to, keys[i].size, value)) return "a line of the manifest is too long";
    }
    return NULL;
}

static bool is_id(const char *id) {
    return only(id, "-_.") && strchr(id, '.') != NULL;
}

const char *apps_check(struct app_info *app) {
    struct app_need need;
    int more;
    if (!only(app->name, "-_")) return "the folder's name is not a short name";
    if (app->title[0] == '\0') return "the manifest has no name";
    if (app->version[0] == '\0') return "the manifest has no version";
    if (!is_id(app->id)) return "the manifest has no id such as org.example.app";
    if (!read_permissions(app)) return "it asks for a permission that this system does not know";
    for (const char *list = app->needs; (more = apps_next_need(&list, &need)) != 0; ) {
        if (more < 0) return "its list of what it needs is not 'ID VERSION, ID VERSION'";
    }
    return NULL;
}

bool apps_split(char *line, char **key, char **value) {
    char *start = trim(line), *equals = strchr(start, '=');
    if (equals == NULL) return false;
    *equals = '\0';
    *key = trim(start);
    *value = trim(equals + 1);
    return true;
}

const char *apps_read(const char *dir, struct app_info *out) {
    char line[256], path[192], program[128] = "", icon[128] = "", *key, *value;
    const char *name = strrchr(dir, '/') ? strrchr(dir, '/') + 1 : dir, *problem = NULL;
    memset(out, 0, sizeof(*out));
    if (!only(name, "-_") || !put(out->name, sizeof(out->name), name)) return "the folder's name is not a short name";
    if (!put(out->dir, sizeof(out->dir), dir)) return "the folder's name is too long";
    out->own = strncmp(dir, APPS_DIR "/", strlen(APPS_DIR) + 1) != 0;
    snprintf(path, sizeof(path), "%s/" MANIFEST_NAME, dir);
    FILE *f = fopen(path, "re");
    if (f == NULL) return "there is no manifest";
    struct stat st;
    if (fstat(fileno(f), &st) < 0 || st.st_size > MANIFEST_MAX) {     /* the kernel reads no more */
        fclose(f);
        return "the manifest is too long";
    }
    while (problem == NULL && fgets(line, sizeof(line), f)) {
        const char *start = trim(line);
        if (*start == '\0' || *start == '#') continue;
        if (!apps_split(line, &key, &value)) problem = "a line of the manifest has no '='";
        else if ((strcmp(key, "program") == 0 && !put(program, sizeof(program), value)) ||
                 (strcmp(key, "icon") == 0 && !put(icon, sizeof(icon), value))) problem = "a line of the manifest is too long";
        else problem = apps_take(out, key, value);
    }
    fclose(f);
    if (problem || (problem = apps_check(out)) != NULL) return problem;
    if (program[0] == '\0' || !file_in(out->program, sizeof(out->program), dir, program)) return "the manifest names no program in its folder";
    if (icon[0] && !file_in(out->icon, sizeof(out->icon), dir, icon)) return "its icon is not in its folder";
    if (access(out->program, X_OK) < 0) return "its program is not there, or cannot be run";
    return NULL;
}

/* ---- Versions, and what an app needs --------------------------------------------------- */

/* Numbers count as numbers, so 1.10 is newer than 1.9. What is not a number
   counts as text, and of two that begin the same the longer one is newer. */
int apps_compare_versions(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            a += strspn(a, "0");
            b += strspn(b, "0");
            size_t n = strspn(a, "0123456789"), m = strspn(b, "0123456789");
            int order = n != m ? (n > m ? 1 : -1) : strncmp(a, b, n);
            if (order) return order;
            a += n;
            b += m;
        } else {
            if (*a != *b) return (unsigned char)*a > (unsigned char)*b ? 1 : -1;
            a++;
            b++;
        }
    }
    return (*a != '\0') - (*b != '\0');
}

int apps_next_need(const char **list, struct app_need *out) {
    char item[96], *version;
    *list += strspn(*list, " \t");
    size_t n = strcspn(*list, ",");
    if (n == 0) return **list == '\0' ? 0 : -1;
    if (n >= sizeof(item)) return -1;
    snprintf(item, sizeof(item), "%.*s", (int)n, *list);
    *list += n + ((*list)[n] == ',');
    char *id = trim(item);
    version = id + strcspn(id, " \t");
    if (*version) *version++ = '\0';
    version = trim(version);
    if ((!is_id(id) && strcmp(id, APPS_SYSTEM) != 0) || strpbrk(version, " \t")) return -1;
    return put(out->id, sizeof(out->id), id) && put(out->version, sizeof(out->version), version) ? 1 : -1;
}

bool apps_system_has(const struct app_need *need) {
    char version[24];
    unsigned have = abi_version();
    snprintf(version, sizeof(version), "%u.%u", have >> 16, have & 0xFFFF);
    return apps_compare_versions(version, need->version) >= 0;
}

/* ---- In words ---------------------------------------------------------------------------- */

static void say(char *out, size_t size, const char *format, ...) {
    size_t used = strlen(out);
    va_list values;
    va_start(values, format);
    vsnprintf(out + used, size - used, format, values);
    va_end(values);
}

void apps_describe(const struct app_info *app, char *out, size_t size) {
    const char *name, *words;
    bool any = false;
    int allows;
    out[0] = '\0';
    say(out, size, "%s %s (%s)\n", app->title, app->version, app->id);
    if (app->about[0]) say(out, size, "%s\n", app->about);
    if (app->opens[0]) say(out, size, "Opens: %s\n", app->opens);
    if (app->needs[0]) say(out, size, "Needs: %s\n", app->needs);
    say(out, size, "It may:\n");
    for (int i = 0; apps_permission(i, &name, &words, &allows); i++) {
        /* `files` says it all: `files-read` goes without saying. `all` alone, too. */
        bool has = (app->denied & allows) == 0, less = false;
        if (allows == DENY_READ && !(app->denied & DENY_WRITE)) less = true;
        if (allows != DENY_ALL && app->denied == 0) less = true;
        if (has && !less) say(out, size, "  %s\n", words);
        any |= has;
    }
    if (!any) say(out, size, "  Nothing special\n");
}

void apps_describe_signer(enum appsign result, const struct appsign_key *by, char *out, size_t size) {
    if (result == APPSIGN_GOOD) snprintf(out, size, "Signed by %s\n", by->name);
    else if (result == APPSIGN_STRANGER) snprintf(out, size, "Signed by somebody this machine does not know\n");
    else if (result == APPSIGN_BAD) snprintf(out, size, "DAMAGED: it was changed after it was signed\n");
    else snprintf(out, size, "Not signed: nobody says who made it\n");
}

/* ---- Who signed it ------------------------------------------------------------------------- */

bool apps_signer(const struct app_info *app, uint8_t id[SHA256_SIZE]) {
    char path[160];
    if (snprintf(path, sizeof(path), "%s/" APPS_SIGNER, app->dir) >= (int)sizeof(path)) return false;
    FILE *f = fopen(path, "re");
    if (f == NULL) return false;
    int n = 0;
    unsigned byte;
    while (n < SHA256_SIZE && fscanf(f, "%2x", &byte) == 1) id[n++] = (uint8_t)byte;
    fclose(f);
    return n == SHA256_SIZE;
}

/* ---- Asking /bin/app ------------------------------------------------------------------------ */

int apps_ask(const char *const words[], char *out, size_t size) {
    int ends[2], status;
    size_t used = 0;
    char *argv[8] = { "app" };
    for (int i = 0; words[i] && i < 6; i++) argv[i + 1] = (char *)words[i];
    out[0] = '\0';
    if (pipe(ends) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(ends[1], STDOUT_FILENO);
        dup2(ends[1], STDERR_FILENO);
        close(ends[0]);
        close(ends[1]);
        execv("/bin/app", argv);
        _exit(127);
    }
    close(ends[1]);
    while (pid > 0) {
        char rest[128];                 /* read all it says, or it would wait for us */
        bool room = used + 1 < size;
        ssize_t n = read(ends[0], room ? out + used : rest, room ? size - 1 - used : sizeof(rest));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (room) used += (size_t)n;
    }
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

bool apps_target(char *out, size_t size) {
    if (geteuid() == 0) return put(out, size, APPS_DIR);
    if (own_dir(out, size)) return true;
    errno = ENOENT;
    return false;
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

/* A name for a line of the user's choices: with no space or '=' in it. */
static bool is_kind(const char *kind) {
    if (strcmp(kind, "text") == 0 || strcmp(kind, "folder") == 0) return true;
    return kind[0] == '.' && strlen(kind) < APP_KIND_MAX && only(kind + 1, "-_+~");
}

void apps_kind(const char *path, char out[APP_KIND_MAX]) {
    const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path, *dot = strrchr(name, '.');
    out[0] = '\0';
    if (is_folder(path)) {
        strcpy(out, "folder");
    } else if (dot && dot > name) {             /* ".profile" has no ending */
        if (!is_kind(dot)) return;
        strcpy(out, dot);
        for (char *p = out; *p; p++) *p = (char)tolower((unsigned char)*p);
    } else if (is_text(path)) {
        strcpy(out, "text");
    }
}

bool apps_names_kind(const struct app_info *app, const char *kind) {
    char word[APP_KIND_MAX];
    for (const char *list = app->opens; next_word(&list, word, sizeof(word)); ) if (strcasecmp(word, kind) == 0) return true;
    return false;
}

static int by_kind(const void *a, const void *b) {
    const char *x = a, *y = b;
    if ((x[0] == '.') != (y[0] == '.')) return x[0] == '.' ? 1 : -1;
    return strcmp(x, y);
}

int apps_kinds(const struct app_info *all, int count, char (*out)[APP_KIND_MAX], int most) {
    int kinds = 0;
    char word[APP_KIND_MAX];
    for (int i = 0; i < count; i++) {
        for (const char *list = all[i].opens; kinds < most && next_word(&list, word, sizeof(word)); ) {
            bool there = false;
            for (char *p = word; *p; p++) *p = (char)tolower((unsigned char)*p);
            for (int k = 0; k < kinds; k++) if (strcmp(out[k], word) == 0) there = true;
            if (!there && is_kind(word)) strcpy(out[kinds++], word);
        }
    }
    qsort(out, (size_t)kinds, sizeof(*out), by_kind);
    return kinds;
}

bool apps_chosen(const char *kind, struct app_info *out) {
    char name[APP_NAME_MAX];
    return kind[0] && setting_get(DEFAULTS_FILE, kind, name, sizeof(name)) && apps_find(name, out);
}

int apps_choose(const char *kind, const char *name) {
    if (is_kind(kind) && (name == NULL || only(name, "-_"))) return setting_set(DEFAULTS_FILE, kind, name);
    errno = EINVAL;
    return -1;
}

bool apps_for_file(const char *path, struct app_info *out) {
    struct app_info chosen;
    char kind[APP_KIND_MAX];
    int count, best = 0, text = -1;
    bool folder = is_folder(path);
    apps_kind(path, kind);
    if (apps_chosen(kind, &chosen) && opens(&chosen, path, folder, &text)) {
        *out = chosen;
        return true;
    }
    struct app_info *all = apps_installed(&count);
    for (int i = 0; i < count; i++) {
        int how_well = opens(&all[i], path, folder, &text);
        if (how_well <= best) continue;
        best = how_well;
        *out = all[i];
    }
    free(all);
    if (best == 1 && apps_chosen("text", &chosen) && opens(&chosen, path, folder, &text)) *out = chosen;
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
