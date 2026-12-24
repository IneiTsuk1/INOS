#include "filemanager.h"
#include "font.h"

#define PATIENCE_MS 400                 /* only what takes longer gets a window */
#define MARGIN      16

enum kind { TRANSFER, DELETE, MEASURE };

struct job {
    enum kind kind;
    char *const *from;                  /* `count` paths */
    char **to;                          /* TRANSFER: where each goes; NULL: it stays */
    int count;
    bool move, replace;
    struct files_job state;
    int error;                          /* the first one */
    volatile bool done;
    uint64_t total;                     /* bytes, once they are counted */
    int files;
};

/* ---- The worker -------------------------------------------------------------------- */

/* Put `from` in the place of `to`, which comes back if that fails. */
static int replace(struct job *j, const char *from, const char *to) {
    char aside[PATH_MAX], dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", to);
    char *slash = strrchr(dir, '/');
    slash[slash == dir] = '\0';
    if (!free_name(aside, dir, ".replaced")) return ENAMETOOLONG;
    if (rename(to, aside) < 0) return errno;
    int error = j->move ? files_move(from, to, &j->state) : files_copy(from, to, &j->state);
    if (error) {
        files_delete(to, NULL);
        rename(aside, to);
        return error;
    }
    return files_delete(aside, NULL);
}

static int do_one(struct job *j, int i) {
    struct stat st;
    if (j->kind == DELETE) return files_delete(j->from[i], &j->state);
    if (j->to[i] == NULL) return 0;
    if (j->replace && lstat(j->to[i], &st) == 0) return replace(j, j->from[i], j->to[i]);
    return j->move ? files_move(j->from[i], j->to[i], &j->state) : files_copy(j->from[i], j->to[i], &j->state);
}

static void *work(void *arg) {
    struct job *j = arg;
    if (j->kind != DELETE && !j->move) {        /* a move is mostly a rename: nothing to count */
        for (int i = 0; i < j->count; i++) files_measure(j->from[i], &j->total, &j->files, &j->state.stop);
    }
    for (int i = 0; i < j->count && j->kind != MEASURE && !j->state.stop; i++) {
        int error = do_one(j, i);
        if (error && j->error == 0) j->error = error;       /* the others may still work */
    }
    __sync_synchronize();
    j->done = true;
    return NULL;
}

/* ---- Watching it ---------------------------------------------------------------------- */

static const char *title_of(const struct job *j) {
    return j->kind == DELETE ? "Deleting" : j->kind == MEASURE ? "Counting" : j->move ? "Moving" : "Copying";
}

static void watch(struct ui *owner, struct job *j) {
    struct ui ui;
    char text[96] = "";
    struct ui_widget words = UI_LABEL_INIT(text), bar = UI_PROGRESS_INIT(1000), stop = UI_BUTTON_INIT("Stop");
    if (ui_open_dialog(&ui, owner, title_of(j), 340, 128, 0) < 0) {
        while (!j->done) usleep(10000);
        return;
    }
    ui_add(&ui, &words);
    ui_add(&ui, &bar);
    ui_add(&ui, &stop);
    ui_place(&words, MARGIN, MARGIN, 308, 20);
    ui_place(&bar, MARGIN, 46, 308, 14);
    ui_place(&stop, 340 - MARGIN - 80, 128 - MARGIN - 28, 80, 28);
    bar.hidden = j->kind != TRANSFER || j->move;
    ui_draw(&ui);
    while (!j->done) {
        struct ui_action a = ui_wait(&ui, 100);
        if (a.kind == UI_CLOSED || a.kind == UI_CLICKED || (a.kind == UI_KEY && a.key == 27)) j->state.stop = true;
        char done[24], all[24];
        size_text(done, sizeof(done), j->kind == MEASURE ? j->total : j->state.bytes);
        size_text(all, sizeof(all), j->total);
        if (j->state.stop) snprintf(text, sizeof(text), "Stopping");
        else if (j->kind == DELETE) snprintf(text, sizeof(text), "%d files deleted", j->state.files);
        else if (j->kind == MEASURE) snprintf(text, sizeof(text), "%s so far", done);
        else if (j->move) snprintf(text, sizeof(text), "%s moved", done);
        else snprintf(text, sizeof(text), "%s of %s", done, all);
        bar.value = j->total ? (int)(j->state.bytes * 1000 / j->total) : 0;
        ui_redraw(&ui, &words);
        ui_redraw(&ui, &bar);
    }
    ui_close(&ui);
}

/* Do it, and say what went wrong. */
static bool run(struct ui *ui, struct job *j) {
    pthread_t worker;
    if (pthread_create(&worker, NULL, work, j) != 0) {
        work(j);                                /* then the window waits */
    } else {
        for (int waited = 0; waited < PATIENCE_MS && !j->done; waited += 5) usleep(5000);
        if (!j->done) watch(ui, j);
        pthread_join(worker, NULL);
    }
    if (j->error && j->error != EINTR) {
        char text[400];
        const char *name = strrchr(j->state.problem, '/');
        snprintf(text, sizeof(text), "%s%s%s%s", name && name[1] ? name + 1 : j->state.problem,
                 j->state.problem[0] ? ": " : "", strerror(j->error), j->count > 1 ? ". The others are done." : ".");
        dialog_message(ui, j->kind == DELETE ? "Not deleted" : j->move ? "Not moved" : "Not copied", text);
    }
    return j->error == 0 && !j->state.stop;
}

bool job_delete(struct ui *ui, char *const *paths, int count) {
    struct job j = { .kind = DELETE, .from = paths, .count = count };
    return run(ui, &j);
}

bool job_measure(struct ui *ui, char *const *paths, int count, uint64_t *bytes, int *files) {
    struct job j = { .kind = MEASURE, .from = paths, .count = count };
    bool ok = run(ui, &j);
    *bytes = j.total;
    *files = j.files;
    return ok;
}

/* ---- Copying and moving ------------------------------------------------------------------ */

bool free_name(char *out, const char *dir, const char *name) {
    struct stat st;
    char other[300];
    if (!files_join(out, dir, name)) return false;
    const char *dot = strrchr(name, '.');
    size_t base = dot && dot > name ? (size_t)(dot - name) : strlen(name);
    for (int n = 2; lstat(out, &st) == 0; n++) {
        snprintf(other, sizeof(other), "%.*s (%d)%s", (int)base, name, n, name + base);
        if (n > 9999 || !files_join(out, dir, other)) return false;
    }
    return true;
}

static void parent_of(char *out, const char *path) {
    snprintf(out, PATH_MAX, "%s", path);
    char *slash = strrchr(out, '/');
    if (slash) slash[slash == out] = '\0';
}

bool job_transfer(struct ui *ui, char *const *paths, int count, const char *to, bool move) {
    enum { CANCEL, SKIP, BOTH, REPLACE };
    char where[PATH_MAX], text[400];
    struct stat st;
    int there = 0, first = -1;
    struct job j = { .kind = TRANSFER, .from = paths, .count = count, .move = move };
    j.to = calloc((size_t)count, sizeof(*j.to));
    if (j.to == NULL) return false;
    for (int i = 0; i < count; i++) {
        const char *name = strrchr(paths[i], '/') + 1;
        parent_of(where, paths[i]);
        bool same = strcmp(where, to) == 0;     /* where it is already */
        if (same && move) continue;
        bool fits = same ? free_name(where, to, name) : files_join(where, to, name);
        j.to[i] = fits ? strdup(where) : NULL;
        if (j.to[i] == NULL || same || lstat(where, &st) < 0) continue;
        if (first < 0) first = i;
        there++;
    }
    bool go = true;
    if (there > 0) {                            /* one question for all */
        const char *name = strrchr(paths[first], '/') + 1;
        if (there == 1) snprintf(text, sizeof(text), "\"%.250s\" is already there.", name);
        else snprintf(text, sizeof(text), "\"%.250s\" and %d more are already there.", name, there - 1);
        int answer = dialog_ask(ui, "Already there", text, (const char *const[]){ "Cancel", "Skip", "Keep both", "Replace" }, 4);
        go = answer > CANCEL;
        j.replace = answer == REPLACE;
        for (int i = first; i < count && (answer == SKIP || answer == BOTH); i++) {
            if (j.to[i] == NULL || lstat(j.to[i], &st) < 0) continue;
            free(j.to[i]);
            j.to[i] = answer == BOTH && free_name(where, to, strrchr(paths[i], '/') + 1) ? strdup(where) : NULL;
        }
    }
    bool ok = go && run(ui, &j);
    for (int i = 0; i < count; i++) free(j.to[i]);
    free(j.to);
    return ok;
}
