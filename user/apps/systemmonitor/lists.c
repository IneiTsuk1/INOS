/* What is in System Monitor's tables: programs, users, services and messages.
   See monitor.h. */
#include "monitor.h"
#include "apps.h"
#include "icon.h"

/* A program's row has its number as its key. These are for the others. */
#define GROUP_KEY(g) (-1 - (int64_t)(g))
#define USER_KEY(u)  (-100 - (int64_t)(u))
#define PLAIN_KEY(i) ((int64_t)1 << 40 | (i))       /* a service, or a message */

enum section { APPS, BACKGROUND, KERNEL, GROUPS };
static const char *const group_names[GROUPS] = { "Apps", "Background processes", "INOS kernel" };
static bool group_open[GROUPS] = { true, true, false };
static unsigned open_users[16];
static int open_user_count;

/* What a column says of a program. */
enum fact { NAME, NUMBER, STATE, USER, CPU, TIME, MEMORY, THREADS };
struct layout { struct table_column column; enum fact fact; };

static const struct layout process_columns[] = {
    { { .title = "Name" }, NAME }, { { .title = "Status", .width = 110 }, STATE },
    { { .title = "CPU", .width = 88, .number = true, .heat = true }, CPU },
    { { .title = "Memory", .width = 104, .number = true, .heat = true }, MEMORY },
};
static const struct layout user_columns[] = {
    { { .title = "User" }, NAME }, { { .title = "PID", .width = 70, .number = true }, NUMBER },
    { { .title = "CPU", .width = 88, .number = true, .heat = true }, CPU },
    { { .title = "Memory", .width = 104, .number = true, .heat = true }, MEMORY },
};
static const struct layout detail_columns[] = {
    { { .title = "Name" }, NAME }, { { .title = "PID", .width = 60, .number = true }, NUMBER },
    { { .title = "Status", .width = 82 }, STATE }, { { .title = "User", .width = 78 }, USER },
    { { .title = "CPU", .width = 66, .number = true }, CPU }, { { .title = "Memory", .width = 88, .number = true }, MEMORY },
    { { .title = "CPU time", .width = 88, .number = true }, TIME }, { { .title = "Threads", .width = 78, .number = true }, THREADS },
};
static const struct layout service_columns[] = {
    { { .title = "Name" }, NAME }, { { .title = "Starts", .width = 120 }, NAME }, { { .title = "State", .width = 220 }, NAME },
};
static const struct layout message_columns[] = {
    { { .title = "Message" }, NAME }, { { .title = "From", .width = 120 }, NAME }, { { .title = "Time", .width = 90 }, NAME },
};
#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))
static const struct { const struct layout *columns; int count; bool sorts; } layouts[PAGES] = {
    [PROCESSES] = { process_columns, COUNT(process_columns), true },
    [USERS]     = { user_columns, COUNT(user_columns), true },
    [DETAILS]   = { detail_columns, COUNT(detail_columns), true },
    [SERVICES]  = { service_columns, COUNT(service_columns), false },
    [MESSAGES]  = { message_columns, COUNT(message_columns), false },
};
static struct { int column; bool down; } orders[PAGES] = {
    [PROCESSES] = { 2, true }, [USERS] = { 2, true }, [DETAILS] = { 4, true },     /* the busiest first */
};

void lists_columns(struct table *t, enum page page) {
    t->column_count = layouts[page].count;
    for (int i = 0; i < t->column_count; i++) t->columns[i] = layouts[page].columns[i].column;
    t->sorted = layouts[page].sorts ? orders[page].column : -1;
    t->down = orders[page].down;
    t->flat = page != PROCESSES && page != USERS;
    t->count = 0;
}

void lists_sort(struct table *t, enum page page, int column) {
    if (!layouts[page].sorts || column < 0 || column >= t->column_count) return;
    bool number = t->columns[column].number;
    orders[page].down = orders[page].column == column ? !orders[page].down : number;    /* words from A, numbers from the largest */
    orders[page].column = column;
    t->sorted = column;
    t->down = orders[page].down;
}

/* ---- Programs ----------------------------------------------------------------------------- */

static const char *title_of(const struct task *t) {
    const struct app *app = names_app(t);
    return app ? app->label : t->name;
}

static enum fact sort_fact;
static bool sort_down, sort_titles;

static int tenths(double percent) {
    return (int)(percent * 10 + 0.5);
}

static int order_of(uint64_t a, uint64_t b) {
    return (a > b) - (a < b);
}

static int compare_facts(const struct task *x, const struct task *y) {
    switch (sort_fact) {
    case NAME:    return sort_titles ? strcasecmp(title_of(x), title_of(y)) : strcasecmp(x->name, y->name);
    case NUMBER:  return 0;                 /* below */
    case STATE:   return strcmp(x->state, y->state);
    case USER:    return strcmp(user_name(x->uid), user_name(y->uid));
    case CPU:     return order_of((uint64_t)tenths(x->busy), (uint64_t)tenths(y->busy));    /* as they are shown */
    case TIME:    return order_of(x->cpu_us, y->cpu_us);
    case MEMORY:  return order_of(x->kb, y->kb);
    case THREADS: return x->threads - y->threads;
    }
    return 0;
}

static int compare(const void *a, const void *b) {
    const struct task *x = *(const struct task *const *)a, *y = *(const struct task *const *)b;
    int by = compare_facts(x, y);
    if (by == 0 && sort_fact == CPU) by = order_of(x->cpu_us, y->cpu_us);
    if (by == 0 && sort_fact != NUMBER) return x->id - y->id;
    if (by == 0) by = x->id - y->id;
    return sort_down ? -by : by;
}

static bool has_word(const char *text, const char *words) {
    size_t n = strlen(words);
    for (; *text; text++) if (strncasecmp(text, words, n) == 0) return true;
    return n == 0;
}

static bool wanted(const struct task *t, const char *words) {
    char number[16];
    snprintf(number, sizeof(number), "%d", t->id);
    return has_word(t->name, words) || has_word(title_of(t), words) || strcmp(number, words) == 0 ||
           (!t->kernel && strcasecmp(user_name(t->uid), words) == 0);
}

/* A share of the whole, as a tint: small ones can be told apart too. */
static float heat_of(double share) {
    return share <= 0 ? 0 : (float)sqrt(share > 1 ? 1 : share);
}

static double memory_share(unsigned long kb) {
    return machine.memory_kb ? (double)kb / (double)machine.memory_kb : 0;
}

static void write_fact(char *out, size_t size, enum fact fact, const struct task *t) {
    unsigned long s = t->cpu_us / 1000000;
    out[0] = '\0';
    if (fact == NUMBER) snprintf(out, size, "%d", t->id);
    else if (fact == STATE) snprintf(out, size, "%c%s", toupper((unsigned char)t->state[0]), t->state[0] ? t->state + 1 : "");
    else if (fact == USER) snprintf(out, size, "%s", t->kernel ? "kernel" : user_name(t->uid));
    else if (fact == CPU) snprintf(out, size, "%.1f%%", t->busy);
    else if (fact == TIME) snprintf(out, size, "%lu:%02lu:%02lu", s / 3600, s / 60 % 60, s % 60);
    else if (fact == MEMORY && !t->kernel) size_words(out, size, t->kb);
    else if (fact == THREADS) snprintf(out, size, "%d", t->threads);
}

static void add_task(struct table *t, enum page page, const struct task *task, int depth) {
    struct table_row *r = table_add(t);
    const struct app *app = names_app(task);
    r->key = task->id;
    r->name = page != DETAILS && app ? app->label : task->name;
    r->icon = app ? app->icon : icon_known(task->name) ? task->name : "program";
    r->depth = depth;
    for (int i = 1; i < layouts[page].count; i++) {
        enum fact fact = layouts[page].columns[i].fact;
        /* Nearly all of them sleep nearly always: here it is only said of those that do not. */
        if (page == PROCESSES && fact == STATE && strcmp(task->state, "running") != 0 && strcmp(task->state, "ready") != 0) continue;
        write_fact(r->cell[i - 1], sizeof(r->cell[0]), fact, task);
        if (fact == CPU) r->heat[i - 1] = heat_of(task->busy / 100);
        if (fact == MEMORY) r->heat[i - 1] = heat_of(memory_share(task->kb));
    }
}

static enum section group_of(const struct task *t) {
    return t->kernel ? KERNEL : names_app(t) ? APPS : BACKGROUND;
}

static void fill_processes(struct table *t, const struct task *const *tasks, int count, bool searching) {
    static char titles[GROUPS][48];
    for (int g = 0; g < GROUPS; g++) {
        int n = 0;
        for (int i = 0; i < count; i++) n += group_of(tasks[i]) == (enum section)g;
        if (n == 0) continue;
        struct table_row *r = table_add(t);
        snprintf(titles[g], sizeof(titles[g]), "%s (%d)", group_names[g], n);
        r->key = GROUP_KEY(g);
        r->name = titles[g];
        r->group = r->opens = true;
        r->open = group_open[g] || searching;
        for (int i = 0; i < count && r->open; i++) if (group_of(tasks[i]) == (enum section)g) add_task(t, PROCESSES, tasks[i], 0);
    }
}

static int open_user(unsigned uid) {
    for (int i = 0; i < open_user_count; i++) if (open_users[i] == uid) return i;
    return -1;
}

struct person { unsigned uid; int programs; double busy; unsigned long kb; char title[48]; };

static int compare_people(const void *a, const void *b) {
    const struct person *x = a, *y = b;
    int by = sort_fact == CPU ? order_of((uint64_t)tenths(x->busy), (uint64_t)tenths(y->busy)) : sort_fact == MEMORY ? order_of(x->kb, y->kb) :
             sort_fact == NAME ? strcasecmp(x->title, y->title) : 0;
    return by == 0 ? (x->uid > y->uid) - (x->uid < y->uid) : sort_down ? -by : by;
}

static void fill_users(struct table *t, const struct task *const *tasks, int count, bool searching) {
    static struct person people[16];
    int n = 0;
    for (int i = 0; i < count; i++) {
        int p = 0;
        if (tasks[i]->kernel) continue;
        while (p < n && people[p].uid != tasks[i]->uid) p++;
        if (p == COUNT(people)) continue;
        if (p == n) people[n++] = (struct person){ .uid = tasks[i]->uid };
        people[p].programs++;
        people[p].busy += tasks[i]->busy;
        people[p].kb += tasks[i]->kb;
    }
    for (int p = 0; p < n; p++) snprintf(people[p].title, sizeof(people[p].title), "%s (%d)", user_name(people[p].uid), people[p].programs);
    qsort(people, (size_t)n, sizeof(people[0]), compare_people);
    for (int p = 0; p < n; p++) {
        struct table_row *r = table_add(t);
        r->key = USER_KEY(people[p].uid);
        r->name = people[p].title;
        r->icon = "person";
        r->opens = true;
        r->open = searching || open_user(people[p].uid) >= 0;
        snprintf(r->cell[1], sizeof(r->cell[1]), "%.1f%%", people[p].busy);
        size_words(r->cell[2], sizeof(r->cell[2]), people[p].kb);
        r->heat[1] = heat_of(people[p].busy / 100);
        r->heat[2] = heat_of(memory_share(people[p].kb));
        for (int i = 0; i < count && r->open; i++) if (!tasks[i]->kernel && tasks[i]->uid == people[p].uid) add_task(t, USERS, tasks[i], 1);
    }
}

static void fill_tasks(struct table *t, enum page page, const char *words) {
    static const struct task *tasks[MOST_TASKS];
    int count = 0;
    for (int i = 0; i < machine.task_count; i++) if (wanted(&machine.tasks[i], words)) tasks[count++] = &machine.tasks[i];
    sort_fact = layouts[page].columns[orders[page].column].fact;
    sort_down = orders[page].down;
    sort_titles = page != DETAILS;
    qsort(tasks, (size_t)count, sizeof(tasks[0]), compare);
    for (int i = 1; i < t->column_count; i++) {
        double percent = layouts[page].columns[i].fact == CPU ? machine.busy : 100 * memory_share(machine.memory_kb - machine.free_kb);
        if (t->columns[i].heat) snprintf(t->columns[i].total, sizeof(t->columns[i].total), "%.0f%%", percent);
    }
    if (page == PROCESSES) fill_processes(t, tasks, count, words[0]);
    else if (page == USERS) fill_users(t, tasks, count, words[0]);
    else for (int i = 0; i < count; i++) add_task(t, DETAILS, tasks[i], 0);
}

/* ---- The others ------------------------------------------------------------------------------ */

static void fill_services(struct table *t, const char *words) {
    static struct service services[MOST_SERVICES];
    int count = look_at_services(services, MOST_SERVICES);
    for (int i = 0; i < count; i++) {
        if (!has_word(services[i].name, words)) continue;
        struct table_row *r = table_add(t);
        r->key = PLAIN_KEY(i);
        r->name = services[i].name;
        r->icon = "nav-services";
        snprintf(r->cell[0], sizeof(r->cell[0]), "%s", services[i].when);
        snprintf(r->cell[1], sizeof(r->cell[1]), "%s", services[i].state);
    }
}

static void fill_messages(struct table *t, const char *words) {
    int count = look_at_messages();
    for (int i = 0; i < count; i++) {
        const struct trouble *m = trouble(i);
        if (!has_word(m->text, words) && !has_word(m->from, words)) continue;
        struct table_row *r = table_add(t);
        r->key = PLAIN_KEY(messages_found() - i);     /* counted from the oldest: it stays chosen when there are new ones */
        r->name = m->text;
        r->icon = m->error ? "mark-bad" : "mark-warning";
        snprintf(r->cell[0], sizeof(r->cell[0]), "%s", m->from);
        snprintf(r->cell[1], sizeof(r->cell[1]), "%s", m->when);
    }
}

void lists_fill(struct table *t, enum page page, const char *words) {
    t->count = 0;
    t->empty = words[0] ? "Nothing here has that in it." : page == MESSAGES ? "No warnings and no errors so far." : "";
    if (page == SERVICES) fill_services(t, words);
    else if (page == MESSAGES) fill_messages(t, words);
    else fill_tasks(t, page, words);
}

void lists_toggle(int64_t key) {
    if (key <= GROUP_KEY(0) && key > GROUP_KEY(GROUPS)) {
        bool *open = &group_open[-1 - key];
        *open = !*open;
    } else if (key <= USER_KEY(0)) {
        unsigned uid = (unsigned)(-100 - key);
        int i = open_user(uid);
        if (i >= 0) open_users[i] = open_users[--open_user_count];
        else if (open_user_count < COUNT(open_users)) open_users[open_user_count++] = uid;
    }
}

const struct task *lists_task(const struct table *t) {
    const struct table_row *r = table_chosen(t);
    for (int i = 0; r && i < machine.task_count; i++) if (machine.tasks[i].id == r->key) return &machine.tasks[i];
    return NULL;
}

int lists_speaker(const struct table *t) {
    const struct table_row *r = table_chosen(t);
    const struct trouble *m = r && r->key >= PLAIN_KEY(0) ? trouble((int)(messages_found() - (r->key - PLAIN_KEY(0)))) : NULL;
    return m ? m->pid : -1;
}
