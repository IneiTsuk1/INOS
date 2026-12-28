/* logs: show the system log, or add to it (docs/logging.md). The Log Viewer
   shows the same in a window. */
#include "libc.h"
#include "log.h"

struct wanted {
    int level;
    const char *program, *topic, *text;
    int pid;                            /* or -1 */
};

static struct wanted wanted = { .level = LOG_INFO, .pid = -1 };
static struct log_entry *kept;          /* the last `room` that fit, in a ring */
static size_t room, count;

static int usage(void) {
    fprintf(stderr, "Usage: logs [-a] [-f] [-n COUNT] [-l LEVEL] [-p PROGRAM|NUMBER] [-t TOPIC] [TEXT]\n"
                    "       logs write [-l LEVEL] [-t TOPIC] MESSAGE\n"
                    "LEVEL: debug, info, warning or error\n");
    return 2;
}

static bool fits(const struct log_entry *e) {
    return e->level >= wanted.level && (wanted.pid < 0 || e->pid == wanted.pid) &&
           (wanted.program == NULL || strcasecmp(e->program, wanted.program) == 0) &&
           (wanted.topic == NULL || strcasecmp(e->topic, wanted.topic) == 0) &&
           (wanted.text == NULL || strcasestr(e->text, wanted.text) != NULL);
}

static void show(const struct log_entry *e) {
    time_t second = (time_t)(e->ms / 1000);
    struct tm t;
    gmtime_r(&second, &t);
    printf("%02d-%02d %02d:%02d:%02d.%03d %-7s ", t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, (int)(e->ms % 1000),
           log_level_name(e->level));
    if (e->pid) printf("%s[%d]", e->program, e->pid);
    else printf("%s", e->program);
    printf("%s%s: %s\n", e->topic[0] ? " " : "", e->topic, e->text);
}

static bool keep(const struct log_entry *e, void *context) {
    (void)context;
    if (fits(e)) kept[count++ % room] = *e;
    return true;
}

static int write_one(int argc, char **argv) {
    int level = LOG_INFO, option;
    const char *topic = NULL;
    char text[LOG_TEXT_MAX + 1] = "";
    optind = 1;
    while ((option = getopt(argc, argv, "l:t:")) != -1) {
        if (option == 'l') level = log_level_from(optarg);
        else if (option == 't') topic = optarg;
        else return usage();
    }
    if (level < 0 || optind == argc) return usage();
    for (int i = optind; i < argc; i++) {
        size_t n = strlen(text);
        snprintf(text + n, sizeof(text) - n, "%s%s", n ? " " : "", argv[i]);
    }
    log_about(topic, level, 0, "%s", text);
    return 0;
}

int main(int argc, char **argv) {
    static struct log_reader reader = { .from = 1 };
    static struct log_entry e;
    bool earlier = false, follow = false;
    long number = 100;
    int option;
    if (argc > 1 && strcmp(argv[1], "write") == 0) return write_one(argc - 1, argv + 1);
    while ((option = getopt(argc, argv, "afn:l:p:t:")) != -1) {
        if (option == 'a') earlier = true;
        else if (option == 'f') follow = true;
        else if (option == 'n') number = strtol(optarg, NULL, 10);
        else if (option == 'l') wanted.level = log_level_from(optarg);
        else if (option == 't') wanted.topic = optarg;
        else if (option == 'p' && isdigit((unsigned char)optarg[0])) wanted.pid = atoi(optarg);
        else if (option == 'p') wanted.program = optarg;
        else return usage();
    }
    if (wanted.level < 0 || number < 1 || number > 10000 || argc - optind > 1) return usage();
    wanted.text = argv[optind];
    room = (size_t)number;
    kept = malloc(room * sizeof(*kept));
    if (kept == NULL) {
        fprintf(stderr, "logs: %s\n", strerror(errno));
        return 1;
    }
    if (earlier) log_kept(log_start_ms(), keep, NULL);
    while (log_next(&reader, &e)) keep(&e, NULL);
    size_t first = count > room ? count - room : 0;
    for (size_t i = first; i < count; i++) show(&kept[i % room]);
    while (follow) {
        usleep(500000);
        while (log_next(&reader, &e)) if (fits(&e)) show(&e);
        if (reader.lost) printf("... some messages came too fast to show\n");
        reader.lost = false;
    }
    return count > 0 ? 0 : 1;
}
