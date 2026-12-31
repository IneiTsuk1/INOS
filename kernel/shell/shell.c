#include <stdarg.h>
#include <stdint.h>
#include "shell.h"
#include "shell_parse.h"
#include "storage.h"
#include "line.h"
#include "console.h"
#include "power.h"
#include "print.h"
#include "string.h"
#include "vfs.h"
#include "path.h"
#include "heap.h"
#include "vars.h"
#include "ubsan.h"
#include "heapdebug.h"
#include "io.h"
#include "keyboard.h"
#include "pipe.h"

static bool disk_ready;
static bool files_ready;

/* The result of the last command, as $?: 0 if it worked, otherwise the
   program's exit code, or 1. */
static int last_status;

static char cwd[PATH_MAX] = "/";

int shell_last_status(void) {
    return last_status;
}

bool shell_files_ready(void) {
    return files_ready;
}

const char *shell_cwd(void) {
    return cwd;
}

void shell_set_cwd(const char *path) {
    memcpy(cwd, path, strlen(path) + 1);         /* already a full path */
    var_set("PWD", cwd, true);                   /* $PWD follows it */
}

bool shell_path(const char *input, char *out) {
    if (path_resolve(cwd, input, out)) return true;
    shell_error("Path too long: %s\n", input);
    return false;
}

/* ---- The commands that are running --------------------------------------- */

/* Where one command's input, output and errors come from and go to. */
struct redirects {
    const char *input;              /* "< file", or NULL           */
    const char *output;             /* "> file" or ">> file"       */
    bool append_output;
    const char *errors;             /* "2> file" or "2>> file"     */
    bool append_errors;
    char names[3][PATH_MAX];        /* the text of the three above */
};

/* One command of a pipeline "A | B | C". Its thread finds it through
   thread_current()->shell_stage. */
struct shell_stage {
    struct words words;
    struct redirects redirects;
    bool good;                      /* its words made sense: it can run   */
    bool failed;                    /* set by shell_error; "&&" looks at it */
    int status;                     /* its exit code */
    bool piped;                     /* a "|" comes before it: never the keyboard */
    struct pipe *in, *out;          /* its ends of the pipes, or NULL */
    char *file;                     /* "< file": what is in it, from kmalloc */
    size_t file_length;
    struct print_capture capture;
    struct captured printed;        /* on its way into `out`, or to "> file" */
    struct captured errors;         /* on its way to "2> file" */
    bool output_gone;               /* nobody reads `out` any more */
    bool cancelled;                 /* Ctrl+C was pressed */
    uint32_t interrupts_seen;
    char buffer[4096];              /* for reading its input */
};

/* For a line with no pipes, and for errors found before a line runs. */
static struct shell_stage lone_stage;

static struct shell_stage *current_stage(void) {
    struct shell_stage *s = thread_current()->shell_stage;
    return s ? s : &lone_stage;
}

void shell_failed(void) {
    struct shell_stage *s = current_stage();
    s->failed = true;
    if (s->status == 0) s->status = 1;
}

void shell_exit_status(int code) {
    struct shell_stage *s = current_stage();
    s->status = code;
    s->failed = code != 0;
}

void shell_error(const char *format, ...) {
    shell_failed();
    va_list args;
    va_start(args, format);
    kvprintf_error(format, args);
    va_end(args);
}

void shell_screen(const char *format, ...) {
    va_list args;
    va_start(args, format);
    kvprintf_screen(format, args);
    va_end(args);
}

/* ---- Ctrl+C -------------------------------------------------------------- */

/* The keyboard's flag can be read once only, but every command of a
   pipeline has to hear of a Ctrl+C: whoever finds the flag counts it here,
   and each command compares the count with the one it saw last. */
static uint32_t interrupts;
static int keyboard_readers;        /* commands reading the keyboard now */

bool shell_interrupted(void) {
    struct shell_stage *s = current_stage();
    if (keyboard_interrupted()) {
        __atomic_add_fetch(&interrupts, 1, __ATOMIC_ACQ_REL);
        kprintf_error("^C\n");
    }
    if (s->interrupts_seen == __atomic_load_n(&interrupts, __ATOMIC_ACQUIRE)) return false;
    s->interrupts_seen++;
    s->cancelled = true;
    return true;
}

bool shell_stopped(void) {
    struct shell_stage *s = current_stage();
    shell_interrupted();                         /* sets s->cancelled */
    return s->cancelled || s->output_gone;
}

void shell_drop_keys(void) {
    if (__atomic_load_n(&keyboard_readers, __ATOMIC_ACQUIRE) > 0) return;
    while (keyboard_poll() >= 0) { }
}

int shell_get_key(void) {
    __atomic_add_fetch(&keyboard_readers, 1, __ATOMIC_ACQ_REL);
    int key = keyboard_getchar();
    __atomic_sub_fetch(&keyboard_readers, 1, __ATOMIC_ACQ_REL);
    return key;
}

/* ---- A command's input and output ----------------------------------------- */

static void close_input(struct shell_stage *s) {
    if (s->in) pipe_close(s->in, false);
    s->in = NULL;
}

static void close_output(struct shell_stage *s) {
    if (s->out) pipe_close(s->out, true);
    s->out = NULL;
}

/* Put what the running command printed so far into its pipe, waiting for
   room if the pipe is full. Once nobody reads it, it is thrown away. */
static void push_output(struct shell_stage *s) {
    struct captured text = print_capture_take(&s->capture);
    if (text.length > 0 && !s->output_gone) {
        int64_t written = pipe_write(s->out, text.data, text.length, false);
        if (written != (int64_t)text.length) s->output_gone = true;
    }
    kfree(text.data);
}

/* print_capture's `ready`: called while the command prints. */
static void output_ready(struct print_capture *c) {
    (void)c;
    push_output(current_stage());
}

void shell_pipes(struct pipe **in, struct pipe **out) {
    struct shell_stage *s = current_stage();
    /* What was printed before the program starts comes before its output. */
    if (s->capture.ready) push_output(s);
    *in = s->in;
    *out = s->capture.ready ? s->out : NULL;     /* NULL with "> file" as well */
}

void shell_close_input(void) {
    close_input(current_stage());
}

bool shell_given_input(const char **data, size_t *length) {
    struct shell_stage *s = current_stage();
    if (s->file == NULL && !s->piped) return false;
    *data = s->file ? s->file : "";
    *length = s->file_length;
    return true;
}

bool shell_input_open(struct shell_input *in, const char *command, const char *name) {
    struct shell_stage *s = current_stage();
    *in = (struct shell_input){ .data = s->buffer, .capacity = sizeof(s->buffer) };
    if (name) {
        char path[PATH_MAX];
        struct vfs_node file;
        if (!shell_path(name, path)) return false;
        if (!vfs_find(path, &file) || file.is_directory) {
            shell_error("%s: no such file: %s\n", command, name);
            return false;
        }
        in->data = (char *)vfs_read_file(&file);
        if (in->data == NULL) {
            shell_error("%s: could not read %s\n", command, name);
            return false;
        }
        in->allocated = in->ended = true;
        in->end = file.size;
    } else if (s->file) {
        in->data = s->file;
        in->end = s->file_length;
        in->ended = true;
    } else if (s->in == NULL && s->piped) {
        in->ended = true;                        /* read to the end before */
    } else if (s->in == NULL) {
        in->keyboard = true;
        shell_screen("(Type lines. Ctrl+D on an empty line ends, Ctrl+C cancels.)\n");
    }
    return true;
}

void shell_input_close(struct shell_input *in) {
    if (in->allocated) kfree(in->data);
    *in = (struct shell_input){ .ended = true };
}

/* Make room after in->end, moving what is there to the front first and
   making the buffer twice as big if that is not enough. */
static bool input_room(struct shell_input *in, size_t room) {
    size_t held = in->end - in->start;
    if (in->start > 0) memmove(in->data, in->data + in->start, held);
    in->start = 0;
    in->end = held;
    if (in->capacity - held >= room) return true;
    char *bigger = kmalloc(in->capacity * 2);
    if (bigger == NULL) return false;
    memcpy(bigger, in->data, held);
    if (in->allocated) kfree(in->data);
    in->data = bigger;
    in->allocated = true;
    in->capacity *= 2;
    return true;
}

/* Wait for more input and add it to in->data. False if there is no more. */
static bool input_more(struct shell_input *in) {
    if (in->ended) return false;
    struct shell_stage *s = current_stage();
    if (s->capture.ready) push_output(s);        /* do not sit on it while waiting */
    if (!input_room(in, LINE_MAX + 1)) {
        shell_error("Out of memory for the input\n");
        in->ended = in->cancelled = true;
        return false;
    }
    if (in->keyboard) {
        char *line = in->data + in->end;
        __atomic_add_fetch(&keyboard_readers, 1, __ATOMIC_ACQ_REL);
        enum line_result result = line_read("", line, NULL);
        __atomic_sub_fetch(&keyboard_readers, 1, __ATOMIC_ACQ_REL);
        if (result == LINE_OK) {
            size_t length = strlen(line);
            line[length] = '\n';
            in->end += length + 1;
            return true;
        }
        if (result == LINE_CANCELLED) {
            in->cancelled = true;
            shell_failed();
        }
        in->ended = true;
        return false;
    }
    int64_t n = pipe_read(s->in, in->data + in->end, in->capacity - in->end, false);
    if (n <= 0) {
        in->ended = true;
        close_input(s);
        return false;
    }
    in->end += (size_t)n;
    return true;
}

/* Ends the input early if the command should stop. */
static bool input_stopped(struct shell_input *in) {
    if (!shell_stopped()) return false;
    if (current_stage()->cancelled) shell_failed();
    in->ended = in->cancelled = true;
    in->start = in->end;
    return true;
}

bool shell_input_piece(struct shell_input *in, const char **text, size_t *length) {
    if (input_stopped(in)) return false;
    if (in->start == in->end && !input_more(in)) return false;
    *text = in->data + in->start;
    *length = in->end - in->start;
    if (*length > sizeof(lone_stage.buffer)) *length = sizeof(lone_stage.buffer);
    in->start += *length;
    return true;
}

bool shell_input_line(struct shell_input *in, const char **line, size_t *length) {
    if (input_stopped(in)) return false;
    size_t n = 0;                                /* looked at, without a '\n' */
    for (;;) {
        while (in->start + n < in->end && in->data[in->start + n] != '\n') n++;
        if (in->start + n < in->end) break;      /* a whole line */
        if (!input_more(in)) {
            if (n == 0 || in->cancelled) return false;
            break;                               /* the last one has no '\n' */
        }
    }
    *line = in->data + in->start;
    *length = n;
    in->start += n;
    if (in->start < in->end) in->start++;        /* and its '\n' */
    return true;
}

/* ---- The commands the shell itself provides ----------------------------- */

static void cmd_help(int argc, char **argv);
static void cmd_history(int argc, char **argv);
static void cmd_man(int argc, char **argv);

static void cmd_clear(int argc, char **argv) {
    (void)argc; (void)argv;
    console_clear();
}

/* true and false do nothing but succeed or fail: handy with && and ||. */
static void cmd_true(int argc, char **argv) {
    (void)argc; (void)argv;
}

static void cmd_false(int argc, char **argv) {
    (void)argc; (void)argv;
    shell_failed();
}

/* ---- Variables ------------------------------------------------------------ */

static void print_variable(const char *name, const char *value, bool exported) {
    (void)exported;
    kprintf("%s=%s\n", name, value);
}

static void print_exported(const char *name, const char *value, bool exported) {
    if (exported) kprintf("%s=%s\n", name, value);
}

/* "NAME=value": set NAME. Returns false (after an error) if it cannot. */
static bool assign(const char *word, bool exported) {
    const char *equals = word;
    while (*equals && *equals != '=') equals++;
    char name[VAR_NAME_MAX];
    size_t length = equals - word;
    if (!var_valid_name(word, length)) {
        shell_error("Not a valid variable name: %s\n", word);
        return false;
    }
    memcpy(name, word, length);
    name[length] = '\0';
    if (!var_set(name, *equals ? equals + 1 : "", exported)) {
        shell_error("%s: value too long, or too many variables\n", name);
        return false;
    }
    return true;
}

/* Is `word` an assignment such as "NAME=value"? */
static bool is_assignment(const char *word) {
    size_t length = 0;
    while (word[length] && word[length] != '=') length++;
    return word[length] == '=' && var_valid_name(word, length);
}

static void cmd_set(int argc, char **argv) {
    (void)argc; (void)argv;
    var_each(print_variable);
}

static void cmd_env(int argc, char **argv) {
    (void)argc; (void)argv;
    var_each(print_exported);
}

static void cmd_export(int argc, char **argv) {
    if (argc == 1) {                             /* just "export": list them */
        var_each(print_exported);
        return;
    }
    for (int i = 1; i < argc; i++) {
        if (is_assignment(argv[i])) assign(argv[i], true);    /* export NAME=value */
        else if (!var_export(argv[i])) shell_error("export: no variable called %s\n", argv[i]);
    }
}

static void cmd_unset(int argc, char **argv) {
    if (argc < 2) {
        shell_usage(argv[0]);
        return;
    }
    for (int i = 1; i < argc; i++) {
        if (!var_unset(argv[i])) shell_error("unset: no variable called %s\n", argv[i]);
    }
}

static const struct command shell_commands[] = {
    { "help",    "help [COMMAND]", "list the commands, or explain one", NEEDS_NOTHING, cmd_help },
    { "man",     "man COMMAND",    "the manual page for a command (or: COMMAND --help)", NEEDS_NOTHING, cmd_man },
    { "history", "history",        "list the commands you typed, numbered for !N", NEEDS_NOTHING, cmd_history },
    { "set",     "set",            "list the shell's variables",    NEEDS_NOTHING, cmd_set },
    { "export",  "export [NAME[=VALUE]]...", "give variables to programs too (no NAME: list them)", NEEDS_NOTHING, cmd_export },
    { "unset",   "unset NAME...",  "remove variables",              NEEDS_NOTHING, cmd_unset },
    { "env",     "env",            "list the exported variables",   NEEDS_NOTHING, cmd_env },
    { "true",    "true",           "do nothing, and succeed",       NEEDS_NOTHING, cmd_true },
    { "false",   "false",          "do nothing, and fail",          NEEDS_NOTHING, cmd_false },
    { "clear",   "clear",          "clear the screen (or press Ctrl+L)", NEEDS_NOTHING, cmd_clear },
    { NULL, NULL, NULL, NEEDS_NOTHING, NULL },
};

/* Every table of commands, searched in this order. */
static const struct command *const tables[] = {
    shell_commands, system_commands, process_commands, disk_commands,
    hardware_commands, demo_commands, file_commands, text_commands, edit_commands,
    tar_commands, net_commands, gfx_commands, perf_commands, sched_commands, memory_commands,
};
#define TABLE_COUNT (sizeof(tables) / sizeof(tables[0]))

static const struct command *find_command(const char *name) {
    for (size_t t = 0; t < TABLE_COUNT; t++) {
        for (const struct command *c = tables[t]; c->name; c++) {
            if (strcmp(c->name, name) == 0) return c;
        }
    }
    return NULL;
}

static void cmd_help(int argc, char **argv) {
    if (argc > 1) {
        const struct command *c = find_command(argv[1]);
        if (c == NULL) shell_error("help: no command called %s\n", argv[1]);
        else kprintf("%s\n  %s\n", c->usage, c->about);
        return;
    }
    for (size_t t = 0; t < TABLE_COUNT; t++) {
        for (const struct command *c = tables[t]; c->name; c++) {
            kprintf("  %s", c->usage);
            for (size_t i = strlen(c->usage); i < 22; i++) kprintf(" ");   /* line up */
            kprintf("%s\n", c->about);
        }
    }
    kprintf("Keys: Up/Down history, Tab completes, Ctrl+R searches, Ctrl+C cancels.\n");
    kprintf("Page Up and Page Down scroll through earlier output, a line at a time.\n");
    kprintf("Join commands: A && B, A || B, A ; B, A | B. Quote with \"...\".\n");
    kprintf("Redirect: A > FILE, A >> FILE, A < FILE, A 2> FILE, A 2>> FILE.\n");
    kprintf("Patterns: * and ? match names, {1..10} counts. Try: man ls\n");
}

/* The page in /man (root/man here), if there is one: more than the table has. */
static bool print_manual_file(const char *name) {
    static const char folder[] = "/man/";
    char path[PATH_MAX];
    if (!files_ready || strlen(name) + sizeof(folder) > sizeof(path)) return false;
    for (const char *p = name; *p; p++) if (*p == '/') return false;
    memcpy(path, folder, sizeof(folder) - 1);
    memcpy(path + sizeof(folder) - 1, name, strlen(name) + 1);
    struct vfs_node file;
    if (!vfs_find(path, &file) || file.is_directory) return false;
    char *text = (char *)vfs_read_file(&file);
    if (text == NULL) return false;
    kprintf("%s", text);
    kfree(text);
    return true;
}

static void cmd_man(int argc, char **argv) {
    if (argc != 2) {
        shell_usage(argv[0]);
        return;
    }
    if (print_manual_file(argv[1])) return;
    const struct command *c = find_command(argv[1]);
    if (c == NULL) {
        shell_error("man: no manual page for %s\n", argv[1]);
        return;
    }
    kprintf("NAME\n    %s - %s\n\nUSAGE\n    %s\n", c->name, c->about, c->usage);
    if (c->needs & (NEEDS_DISK | NEEDS_FILES)) {
        kprintf("\nNEEDS\n    %s\n", c->needs & NEEDS_DISK ? "a disk" : "a mounted file system");
    }
}

static void cmd_history(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int n = line_history_first(); n <= line_history_last(); n++) {
        kprintf("%5d  %s\n", n, line_history_get(n));
    }
}

void shell_usage(const char *name) {
    const struct command *c = find_command(name);
    if (c) shell_error("Usage: %s\n", c->usage);
    else shell_failed();
}

void shell_join(int argc, char **argv, int from, char *out, size_t size) {
    size_t used = 0;
    for (int i = from; i < argc; i++) {
        for (const char *p = argv[i]; *p && used + 1 < size; p++) out[used++] = *p;
        if (i + 1 < argc && used + 1 < size) out[used++] = ' ';
    }
    out[used] = '\0';
}

/* ---- Tab completion ----------------------------------------------------- */

static line_add_fn adding;          /* where completions go */
static char completion_dir[LINE_MAX];   /* the "docs/" part of "docs/A-L" */

static bool add_file(const struct vfs_node *entry, void *context) {
    (void)context;
    char candidate[MATCH_MAX];
    size_t dir_length = strlen(completion_dir);
    size_t name_length = strlen(entry->name);
    if (dir_length + name_length + 2 > sizeof(candidate)) return true;
    memcpy(candidate, completion_dir, dir_length);
    memcpy(candidate + dir_length, entry->name, name_length);
    size_t n = dir_length + name_length;
    if (entry->is_directory) candidate[n++] = '/';
    candidate[n] = '\0';
    adding(candidate);
    return true;
}

static void complete(const char *word, size_t length, int word_number, line_add_fn add) {
    if (word_number == 0) {                      /* the first word: a command */
        for (size_t t = 0; t < TABLE_COUNT; t++) {
            for (const struct command *c = tables[t]; c->name; c++) add(c->name);
        }
        return;
    }
    if (!files_ready) return;
    /* Any later word: a path. List the directory part, offer the names in it. */
    size_t slash = length;
    while (slash > 0 && word[slash - 1] != '/') slash--;
    memcpy(completion_dir, word, slash);
    completion_dir[slash] = '\0';
    adding = add;
    char dir[PATH_MAX];                          /* relative to the working directory */
    if (path_resolve(cwd, slash ? completion_dir : ".", dir)) vfs_list(dir, add_file, NULL);
}

/* ---- Running commands ----------------------------------------------------- */

static bool run_words(struct words *w) {
    if (w->argc == 0) return true;               /* only "> file": nothing to run */
    /* A line of nothing but NAME=value words sets variables. */
    int assignments = 0;
    while (assignments < w->argc && is_assignment(w->argv[assignments])) assignments++;
    if (assignments == w->argc) {
        for (int i = 0; i < w->argc; i++) assign(w->argv[i], false);
        return !current_stage()->failed;
    }
    if (assignments > 0) {
        shell_error("NAME=value before a command is not supported: set it on its own first\n");
        return false;
    }
    const struct command *c = find_command(w->argv[0]);
    if (c == NULL) {
        shell_error("Unknown command: %s (type help)\n", w->argv[0]);
    } else if ((c->needs & NEEDS_DISK) && !disk_ready) {
        shell_error("No disk.\n");
    } else if ((c->needs & NEEDS_FILES) && !files_ready) {
        shell_error("No file system.\n");
    } else if (w->argc > 1 && strcmp(w->argv[1], "--help") == 0) {
        kprintf("Usage: %s\n  %s\n", c->usage, c->about);
    } else {
        c->run(w->argc, w->argv);
    }
    return !current_stage()->failed;
}

/* Write what was caught into the file a redirect named. */
static bool save_caught(const char *file, struct captured *caught, bool append) {
    bool ok = shell_write_file(file, caught->data ? caught->data : "", caught->length, append);
    kfree(caught->data);
    *caught = (struct captured){ NULL, 0, 0 };
    return ok;
}

/* Work out one command of a pipeline, from its tokens (up to a "|" or the
   end): its words and redirects go into `s`. False after an error. */
static bool read_stage(struct token *tokens, int count, struct shell_stage *s) {
    struct words *w = &s->words;
    struct redirects *r = &s->redirects;
    for (int i = 0; i < count; i++) {
        enum token_kind kind = tokens[i].kind;
        if (kind == TOKEN_WORD) {
            char text[1024];
            bool quoted;
            if (!shell_word_text(&tokens[i], text, sizeof(text), &quoted)) return false;
            bool ok = quoted ? shell_add_word(w, text, strlen(text)) : shell_expand_word(w, text);
            if (!ok) return false;
            continue;
        }
        /* A redirect: the next token is the file's name. */
        if (i + 1 == count || tokens[i + 1].kind != TOKEN_WORD) {
            shell_error("%s needs a file name after it\n", shell_operator_name(kind));
            return false;
        }
        /* Each kind of redirect keeps its file name in a buffer of its own. */
        char *file = r->names[kind == TOKEN_FROM_FILE ? 0 :
                              kind == TOKEN_TO_FILE || kind == TOKEN_ADD_TO_FILE ? 1 : 2];
        bool quoted;
        if (!shell_word_text(&tokens[++i], file, PATH_MAX, &quoted)) return false;
        if (kind == TOKEN_FROM_FILE) {
            r->input = file;
        } else if (kind == TOKEN_TO_FILE || kind == TOKEN_ADD_TO_FILE) {
            r->output = file;
            r->append_output = kind == TOKEN_ADD_TO_FILE;
        } else {
            r->errors = file;
            r->append_errors = kind == TOKEN_ADD_ERRORS_TO_FILE;
        }
    }
    return true;
}

/* "< file": the file's text is the input, in place of any pipe. */
static bool read_input_file(struct shell_stage *s) {
    char path[PATH_MAX];
    struct vfs_node file;
    if (!shell_path(s->redirects.input, path)) return false;
    if (!vfs_find(path, &file) || file.is_directory ||
        (s->file = (char *)vfs_read_file(&file)) == NULL) {
        shell_error("%s: cannot read it\n", s->redirects.input);
        return false;
    }
    s->file_length = file.size;
    return true;
}

/* Run one command on the thread that calls this, and close its pipes. */
static void run_stage(struct shell_stage *s) {
    struct thread *me = thread_current();
    const struct redirects *r = &s->redirects;
    me->shell_stage = s;
    if (s->good && (r->input == NULL || read_input_file(s))) {
        /* Catch the output if it goes into a pipe or a file, and the
           errors if they go into a file. */
        bool to_pipe = s->out != NULL && r->output == NULL;
        s->capture.output = to_pipe || r->output ? &s->printed : NULL;
        s->capture.errors = r->errors ? &s->errors : NULL;
        s->capture.ready = to_pipe ? output_ready : NULL;
        print_capture_start(&s->capture);
        if (!run_words(&s->words)) shell_failed();
        if (to_pipe) push_output(s);             /* what is left */
        print_capture_stop(&s->capture);
        s->capture.ready = NULL;
        kfree(s->file);
        s->file = NULL;
        /* Save the errors first: if writing the output fails, that error
           message should still reach the screen. */
        if (r->errors && !save_caught(r->errors, &s->errors, r->append_errors)) shell_failed();
        if (r->output && !save_caught(r->output, &s->printed, r->append_output)) shell_failed();
    } else {
        shell_failed();
    }
    close_input(s);
    close_output(s);
    me->shell_stage = NULL;
}

/* How many commands of the running pipeline have a thread that has not
   finished. The lock is static, unlike the stages: the last thread may
   still be letting go of it when the shell has freed those. */
static struct lock threads_lock;
static struct wait_queue threads_done;
static int threads_running;

static void stage_thread(void *arg) {
    run_stage(arg);
    lock_acquire(&threads_lock);
    if (--threads_running == 0) wait_queue_wake_all(&threads_done);
    lock_release(&threads_lock);
}

/* Does this command read what is piped into it? */
static bool reads_input(const struct shell_stage *s) {
    if (!s->good || s->redirects.input || s->words.argc == 0) return false;
    const struct command *c = find_command(s->words.argv[0]);
    return c != NULL && (c->needs & READS_INPUT) != 0;
}

/* Run "A | B | C" with all of them going at once, each one's output going
   down a kernel pipe into the next. The commands that read input get a
   thread each. The others run here, in order: they never wait for one
   another, because their own ends of the pipes in front of them are
   closed before the first one starts. So they can keep things in static
   data, and change the shell's (cd, export). */
static void run_stages(struct shell_stage *stages, int count) {
    for (int i = 0; i + 1 < count; i++) {
        struct pipe *p = pipe_create();
        if (p == NULL) {
            shell_error("Out of memory for pipes\n");
            for (int k = 0; k < i; k++) {
                close_output(&stages[k]);
                close_input(&stages[k + 1]);
            }
            stages[count - 1].failed = true;
            stages[count - 1].status = 1;
            return;
        }
        stages[i].out = stages[i + 1].in = p;
        stages[i + 1].piped = true;
    }
    bool threaded[MAX_TOKENS];
    for (int i = 0; i < count; i++) {
        threaded[i] = count > 1 && reads_input(&stages[i]);
        if (!threaded[i]) close_input(&stages[i]);
    }
    for (int i = 0; i < count; i++) {
        if (!threaded[i]) continue;
        lock_acquire(&threads_lock);
        threads_running++;
        lock_release(&threads_lock);
        if (thread_create(stages[i].words.argv[0], stage_thread, &stages[i]) >= 0) continue;
        lock_acquire(&threads_lock);
        threads_running--;
        lock_release(&threads_lock);
        shell_error("Out of memory: could not start %s\n", stages[i].words.argv[0]);
        stages[i].good = false;                  /* closes its pipes below, and fails */
        threaded[i] = false;
    }
    for (int i = 0; i < count; i++) if (!threaded[i]) run_stage(&stages[i]);
    lock_acquire(&threads_lock);
    while (threads_running > 0) wait_queue_sleep(&threads_done, &threads_lock);
    lock_release(&threads_lock);
}

/* Run the pipeline in `tokens`. True if its last command worked. */
static bool run_pipeline(struct token *tokens, int count) {
    int pipes = 0;
    for (int i = 0; i < count; i++) if (tokens[i].kind == TOKEN_PIPE) pipes++;
    size_t size = sizeof(struct shell_stage) * (size_t)(pipes + 1);
    memset(&lone_stage, 0, sizeof(lone_stage));
    struct shell_stage *stages = pipes > 0 ? kmalloc(size) : &lone_stage;
    if (stages == NULL) {
        shell_error("Out of memory\n");
        return false;
    }
    if (pipes > 0) memset(stages, 0, size);
    keyboard_interrupted();                      /* forget an old Ctrl+C */
    uint32_t interrupts_before = interrupts;
    shell_save_environment();

    int start = 0;
    for (int i = 0; i <= pipes; i++) {
        int end = start;
        while (end < count && tokens[end].kind != TOKEN_PIPE) end++;
        stages[i].interrupts_seen = interrupts_before;
        stages[i].good = read_stage(tokens + start, end - start, &stages[i]);
        start = end + 1;
    }
    run_stages(stages, pipes + 1);
    if (interrupts != interrupts_before) shell_drop_keys();
    const struct shell_stage *last = &stages[pipes];
    bool worked = !last->failed;
    lone_stage.status = last->status;            /* for $? */
    if (pipes > 0) kfree(stages);
    return worked;
}

/* Run a whole line. ";" splits it into lists that always run. Inside a
   list, "&&" runs the next pipeline only if the last one that ran worked,
   and "||" only if it failed. So "cd x && ls || echo no" prints "no" if
   either cd or ls failed, just as in bash. */
static void run_line(const char *line) {
    static struct token tokens[MAX_TOKENS];
    int count = shell_tokenize(line, tokens);
    if (count < 0 || !shell_check_operators(tokens, count)) return;
    bool worked = true;
    enum token_kind before = TOKEN_THEN;         /* what joins this pipeline to the last */
    int start = 0;
    while (start < count) {
        int end = start;
        while (end < count && tokens[end].kind != TOKEN_AND &&
               tokens[end].kind != TOKEN_OR && tokens[end].kind != TOKEN_THEN) end++;
        bool run = before == TOKEN_THEN || (before == TOKEN_AND && worked) ||
                   (before == TOKEN_OR && !worked);
        if (run) {
            worked = run_pipeline(tokens + start, end - start);
            /* For $?: 0, or the failed command's code (at least 1). */
            last_status = worked ? 0 : lone_stage.status ? lone_stage.status : 1;
        }
        if (end == count) break;
        before = tokens[end].kind;
        start = end + 1;
    }
}

/* "!!" is the last command, "!N" is command number N from `history`.
   Returns false if there is no such command. */
static bool expand_history(char *line) {
    if (line[0] != '!') return true;
    const char *found;
    if (strcmp(line, "!!") == 0) {
        found = line_history_get(line_history_last());
    } else {
        int n = 0;
        for (const char *p = line + 1; *p >= '0' && *p <= '9'; p++) n = n * 10 + (*p - '0');
        found = line_history_get(n);
    }
    if (found == NULL) {
        shell_error("%s: no such command in the history\n", line);
        return false;
    }
    memcpy(line, found, strlen(found) + 1);
    kprintf("%s\n", line);                       /* show what is being run */
    return true;
}

/* Build the prompt from $PS1: \u is the user, \w the working directory.
   The default, "\u:\w> ", gives "root:/home> ". */
static void make_prompt(char *out, size_t size) {
    const char *format = var_get("PS1", 3);
    const char *user = var_get("USER", 4);
    if (format == NULL) format = "\\u:\\w> ";
    size_t used = 0;
    for (const char *p = format; *p && used + 1 < size; p++) {
        const char *insert = NULL;
        if (p[0] == '\\' && p[1] == 'u') insert = user ? user : "";
        if (p[0] == '\\' && p[1] == 'w') insert = cwd;
        if (insert == NULL) {
            out[used++] = *p;
            continue;
        }
        for (; *insert && used + 1 < size; insert++) out[used++] = *insert;
        p++;                                     /* skip the letter after '\' */
    }
    out[used] = '\0';
}

static void shell_setup(bool have_disk, bool have_files) {
    disk_ready = have_disk;
    files_ready = have_files;
    /* The variables every Unix shell starts with. */
    var_set("HOME", HOME_DIR, true);
    var_set("USER", "root", true);
    var_set("PS1", "\\u:\\w> ", false);
    shell_set_cwd("/");                          /* sets $PWD */
    struct vfs_node home;                        /* start at home, if there is one */
    if (files_ready && vfs_find(HOME_DIR, &home) && home.is_directory) shell_set_cwd(HOME_DIR);
}

/* ---- The self-test (make test) ------------------------------------------ */

#define SELFTEST_SCRIPT "/tests/selftest.sh"

/* Run every line of the script. A line fails if its exit status is not 0.
   Returns how many failed, or -1 if the script cannot be read. */
static int run_script(const char *path, int *passed) {
    struct vfs_node file;
    uint8_t *text;
    if (!vfs_find(path, &file) || file.is_directory || (text = vfs_read_file(&file)) == NULL) {
        return -1;
    }
    char line[LINE_MAX];
    int failed = 0;
    *passed = 0;
    for (const char *p = (const char *)text; *p; ) {
        const char *end = p;
        while (*end && *end != '\n') end++;
        size_t length = (size_t)(end - p);
        if (length >= sizeof(line)) length = sizeof(line) - 1;
        memcpy(line, p, length);
        line[length] = '\0';
        p = *end ? end + 1 : end;
        while (length > 0 && (line[length - 1] == ' ' || line[length - 1] == '\r')) line[--length] = '\0';
        const char *command = line;
        while (*command == ' ') command++;
        if (*command == '\0' || *command == '#') continue;
        kprintf("selftest> %s\n", command);
        last_status = 1;                    /* a line that runs nothing (bad syntax) fails */
        run_line(command);
        if (last_status == 0) {
            (*passed)++;
        } else {
            failed++;
            kprintf("selftest: FAILED (status %d): %s\n", last_status, command);
        }
    }
    kfree(text);
    return failed;
}

void shell_selftest(bool have_disk, bool have_files) {
    thread_current()->answers_person = true;    /* what the shell says is not for the log */
    shell_setup(have_disk, have_files);
    int passed = 0;
    int failed = files_ready ? run_script(SELFTEST_SCRIPT, &passed) : -1;
    if (failed < 0) kprintf("selftest: cannot read %s\n", SELFTEST_SCRIPT);
    else kprintf("selftest: %d passed, %d failed\n", passed, failed);
    if (ubsan_list() > 0 && failed == 0) failed = 1;     /* a UBSan kernel (ubsan.h) */
    /* The heap must be whole after all that, and nothing may have misused it. */
    heap_check();
    heap_report_pending();
    if (heap_error_count() > 0) {
        kprintf("selftest: FAILED: %lu heap errors ([HEAP] above)\n", heap_error_count());
        if (failed == 0) failed = 1;
    }
    storage_sync();                         /* fsck.fat checks the disk afterwards */
    kprintf(failed == 0 ? "selftest: PASS\n" : "selftest: FAIL\n");
    power_end_test(failed == 0);            /* without QEMU's device for it, just stop */
    for (;;) __asm__ volatile ("cli; hlt");
}

void shell_run(bool have_disk, bool have_files) {
    char line[LINE_MAX];
    char prompt[PATH_MAX + VAR_VALUE_MAX];
    thread_current()->answers_person = true;
    shell_setup(have_disk, have_files);
    kprintf("\nType help and press Enter.\n");
    for (;;) {
        make_prompt(prompt, sizeof(prompt));
        enum line_result result = line_read(prompt, line, complete);
        if (result == LINE_END) {
            kprintf("(Ctrl+D ends a session, but this shell is all there is. Type reboot to restart.)\n");
            continue;
        }
        size_t length = strlen(line);            /* Tab can leave a space at the end */
        while (length > 0 && line[length - 1] == ' ') line[--length] = '\0';
        if (result == LINE_CANCELLED || !expand_history(line)) continue;
        line_history_add(line);
        run_line(line);
    }
}
