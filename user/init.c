/* init [desktop]: the first program. The kernel starts it when the disks
   and the network are ready. It starts the services in /etc/services, each
   when what comes before it is ready, starts the ones that crash again, and
   ends them all before the machine goes off. `service` and `shutdown` ask it
   to do things (lib/service.h); the kernel sends SIGUSR1 to restart the
   machine and SIGUSR2 to switch it off (the power button).

   lib/servicelist.h says what a line of /etc/services looks like, and works
   out the order. Here is what each service does now. Nothing here waits for
   one service: step() does whatever can be done at once, and the main loop
   calls it again when something has changed.                                */
#include "libc.h"
#include "poll.h"
#include "service.h"
#include "servicelist.h"
#include "sys/reboot.h"

#define SERVICES_FILE "/etc/services"
#define MAX_ARGS      16
#define STOP_MS       8000          /* from SIGTERM to SIGKILL */
#define QUICK_MS      60000         /* this many ends, this close together, and we give up: */
#define QUICK_ENDS    5
#define MAX_CLIENTS   8             /* that have connected, and are not answered yet */
#define CLIENT_MS     1000          /* so long we wait for one to say what it wants */

enum state {
    STOPPED,                        /* nobody wants it */
    WAITING,                        /* it starts when what comes before it is ready */
    STARTING,                       /* it runs, and is not ready yet */
    RUNNING,
    STOPPING,                       /* it has got SIGTERM */
    AGAIN,                          /* it failed, and starts again in a moment */
    ENDED,                          /* by itself, with exit code 0 */
    FAILED,                         /* and we gave up */
};

/* services[i] is what list.lines[i] does. Sets of them are bits, as there. */
struct service {
    enum state state;
    bool wanted;                    /* it should run, if it can */
    bool late;                      /* STOPPING, because it did not get ready in time */
    bool killed;                    /* STOPPING, and SIGTERM was not enough */
    char argument[88];              /* from `service start NAME ARGUMENT` */
    pid_t pid;                      /* 0: it does not run */
    int ready_fd;                   /* STARTING, ready=tell: it writes to this pipe; or -1 */
    int64_t started;
    int64_t next;                   /* AGAIN: when to start it. STARTING, STOPPING: how long it may take */
    int ends;                       /* how often it ended too soon, in a row */
};

static struct service_list list;
static struct service services[MAX_SERVICES];
static int listener = -1;
static struct client {
    int channel;                    /* -1: a free entry */
    int64_t since;
    bool trusted;                   /* it has CAP_SERVICES */
    enum init_message_type asked;   /* INIT_START_SERVICE or INIT_STOP_SERVICE: it waits for */
    int service;                    /*   this one; -1 if it has not asked yet */
} clients[MAX_CLIENTS];
static int wake[2];                 /* a pipe: signal handlers end poll with it */
static volatile sig_atomic_t power; /* 0, SIGUSR1 (restart) or SIGUSR2 (off) */
static bool sleep_asked;

static void on_signal(int sig) {
    int error = errno;
    if (sig != SIGCHLD) power = sig;
    write(wake[1], "", 1);
    errno = error;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static uint32_t bit(int i) {
    return 1u << i;
}

/* ---- /etc/services ----------------------------------------------------------------- */

static void complain(const char *name, const char *what) {
    fprintf(stderr, "init: %s: %s: %s\n", SERVICES_FILE, name, what);
}

static bool read_services(struct service_list *into) {
    char line[512];
    into->count = 0;
    FILE *f = fopen(SERVICES_FILE, "re");
    if (f == NULL) {
        fprintf(stderr, "init: %s: %s\n", SERVICES_FILE, strerror(errno));
        return false;
    }
    for (int number = 1; fgets(line, sizeof(line), f); number++) {
        const char *wrong = service_list_add(into, line);
        if (wrong) fprintf(stderr, "init: %s line %d: %s\n", SERVICES_FILE, number, wrong);
    }
    fclose(f);
    service_list_order(into, complain);
    return true;
}

/* ---- What may run ---------------------------------------------------------------------- */

static bool is_ready(int i) {
    return services[i].state == RUNNING || (services[i].state == ENDED && list.lines[i].ready == READY_END);
}

/* One that `i` needs and that will not get ready unless somebody helps, or -1. */
static int hopeless_need(int i) {
    for (int n = 0; n < list.count; n++) {
        if (!(list.lines[i].needs_all & bit(n)) || is_ready(n)) continue;
        if (!services[n].wanted || services[n].state == FAILED || services[n].state == ENDED) return n;
    }
    return -1;
}

/* Those that run and must not: nobody wants them, or what they need is not
   ready, or is about to stop. */
static uint32_t must_stop(void) {
    uint32_t set = 0, old;
    do {
        old = set;
        for (int i = 0; i < list.count; i++) {
            if (services[i].pid == 0) continue;
            bool stop = !services[i].wanted || (list.lines[i].needs & set);
            for (int n = 0; n < list.count; n++) {
                if ((list.lines[i].needs & bit(n)) && !is_ready(n)) stop = true;
            }
            if (stop) set |= bit(i);
        }
    } while (set != old);
    return set;
}

/* One that `i` has to wait for before it starts, or -1. What it only comes
   after gets one try: if that fails, `i` does not wait for the next. */
static int waits_for(int i) {
    const struct service_line *line = &list.lines[i];
    uint32_t stop = must_stop();                /* ready still, but not for long */
    for (int n = 0; n < list.count; n++) {
        if ((line->needs & bit(n)) && (!is_ready(n) || (stop & bit(n)))) return n;
    }
    for (int n = 0; n < list.count; n++) {
        const struct service *s = &services[n];
        if (!(line->after & bit(n)) || !s->wanted || s->ends > 0) continue;
        if (s->state == STARTING || s->state == STOPPING || (s->state == WAITING && hopeless_need(n) < 0)) return n;
    }
    /* What needs `i` and still runs has to end first: it belongs to the `i` that is gone. */
    for (int n = 0; n < list.count; n++) {
        if ((list.lines[n].needs_all & bit(i)) && services[n].pid) return n;
    }
    return -1;
}

/* ---- Starting and stopping ------------------------------------------------------------ */

static void run_service(const struct service_line *line, const struct service *s, int ready) {
    char text[sizeof(line->command)], *args[MAX_ARGS + 2], *next;
    int n = 0;
    snprintf(text, sizeof(text), "%s", line->command);
    for (char *word = strtok_r(text, " \t", &next); word && n < MAX_ARGS; word = strtok_r(NULL, " \t", &next)) {
        args[n++] = word;
    }
    if (s->argument[0]) args[n++] = (char *)s->argument;
    args[n] = NULL;
    setsid();
    signal(SIGPIPE, SIG_DFL);
    int null = open("/dev/null", O_RDONLY);
    if (null > 0) {
        dup2(null, 0);
        close(null);
    }
    if (ready >= 0) {
        char number[12];
        snprintf(number, sizeof(number), "%d", ready);
        fcntl(ready, F_SETFD, 0);
        setenv(SERVICE_READY_FD, number, 1);
    }
    execv(args[0], args);
    fprintf(stderr, "init: %s: %s: %s\n", line->name, args[0], strerror(errno));
    _exit(127);
}

static void close_ready(struct service *s) {
    if (s->ready_fd >= 0) close(s->ready_fd);
    s->ready_fd = -1;
}

/* We give up on it. Say who cannot start now. */
static void failed(int i) {
    services[i].state = FAILED;
    for (int n = 0; n < list.count; n++) {
        if (services[n].wanted && (list.lines[n].needs_all & bit(i))) {
            fprintf(stderr, "init: %s needs %s, and has to wait\n", list.lines[n].name, list.lines[i].name);
        }
    }
}

static void start_service(int i) {
    const struct service_line *line = &list.lines[i];
    struct service *s = &services[i];
    int ready[2] = { -1, -1 };
    pid_t pid = -1;
    if (line->ready != READY_TELL || pipe2(ready, O_CLOEXEC | O_NONBLOCK) == 0) pid = fork();
    if (pid == 0) run_service(line, s, ready[1]);
    int error = errno;
    if (ready[1] >= 0) close(ready[1]);
    s->ready_fd = ready[0];
    if (pid < 0) {
        fprintf(stderr, "init: cannot start %s: %s\n", line->name, strerror(error));
        close_ready(s);
        failed(i);
        return;
    }
    s->pid = pid;
    s->state = line->ready == READY_START ? RUNNING : STARTING;
    s->late = s->killed = false;
    s->started = now_ms();
    s->next = s->started + line->within * 1000;
}

static void stop_service(struct service *s) {
    kill(s->pid, SIGTERM);
    s->state = STOPPING;
    s->next = now_ms() + STOP_MS;
}

/* One has ended. If it did so by itself it is done if it says so (exit code
   0), and otherwise it starts again, each time a little later. */
static void ended(int i, int status) {
    struct service *s = &services[i];
    const char *name = list.lines[i].name;
    s->pid = 0;
    close_ready(s);
    if (s->state == STOPPING && !s->late) {
        s->state = s->wanted ? WAITING : STOPPED;
        return;
    }
    if (!s->late && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        s->state = ENDED;
        return;
    }
    char how[64];
    if (s->late) snprintf(how, sizeof(how), "not ready in %d seconds", list.lines[i].within);
    else if (WIFSIGNALED(status)) snprintf(how, sizeof(how), "%s", strsignal(WTERMSIG(status)));
    else snprintf(how, sizeof(how), "exit code %d", WEXITSTATUS(status));
    s->ends = s->late || now_ms() - s->started < QUICK_MS ? s->ends + 1 : 1;
    if (s->ends >= QUICK_ENDS || (!s->late && WIFEXITED(status) && WEXITSTATUS(status) == 127)) {
        fprintf(stderr, "init: %s ended (%s), and is not started again\n", name, how);
        failed(i);
        return;
    }
    fprintf(stderr, "init: %s ended (%s): starting it again\n", name, how);
    s->state = AGAIN;
    s->next = now_ms() + 250 * s->ends * s->ends;
}

static void collect_children(void) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < list.count; i++) {
            if (services[i].pid != pid) continue;
            ended(i, status);
            break;
        }
    }
}

/* Has it said that it is ready? If it closed the pipe instead, its time runs out. */
static void hear_service(struct service *s) {
    char byte;
    if (s->ready_fd < 0) return;
    ssize_t n = read(s->ready_fd, &byte, 1);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    close_ready(s);
    if (n == 1 && s->state == STARTING) s->state = RUNNING;
}

/* Do what can be done now for each service. True if something changed, which
   may let others go on. */
static bool step(void) {
    bool changed = false;
    uint32_t stop = must_stop();
    int64_t now = now_ms();
    for (int i = 0; i < list.count; i++) {
        struct service *s = &services[i];
        enum state old = s->state;
        if (s->state == STOPPING) {
            if (now >= s->next && !s->killed) {
                fprintf(stderr, "init: %s does not end: killing it\n", list.lines[i].name);
                kill(s->pid, SIGKILL);
                s->killed = true;
            }
        } else if (stop & bit(i)) {
            /* The last to start is the first to stop. */
            bool first = true;
            for (int n = 0; n < list.count; n++) {
                if ((stop & bit(n)) && (list.lines[n].before & bit(i))) first = false;
            }
            if (first) stop_service(s);
            else if (s->state == STARTING) s->next = now + STOP_MS;     /* not late: it is on its way out */
        } else if (s->state == STARTING) {
            if (now >= s->next) {
                stop_service(s);
                s->late = true;
            }
        } else if (s->pid == 0 && !s->wanted) {
            s->state = STOPPED;
        } else if (s->state == AGAIN) {
            if (now >= s->next) s->state = WAITING;
        } else if (s->state == WAITING) {
            if (waits_for(i) < 0) start_service(i);
        }
        if (s->state != old) changed = true;
    }
    return changed;
}

/* When step() has something to do even if nothing happens until then: in ms, or -1. */
static int next_step(void) {
    int64_t now = now_ms(), wait = -1;
    for (int i = 0; i < list.count; i++) {
        const struct service *s = &services[i];
        if (s->state != AGAIN && s->state != STARTING && (s->state != STOPPING || s->killed)) continue;
        int64_t left = s->next > now ? s->next - now : 0;
        if (wait < 0 || left < wait) wait = left;
    }
    return (int)wait;
}

/* Wait for a signal, a service that gets ready, a client (if `requests`), or `ms`. */
static void wait_for_something(bool requests, int ms) {
    struct pollfd p[2 + MAX_SERVICES + MAX_CLIENTS] = { { .fd = wake[0], .events = POLLIN } };
    char bytes[64];
    int n = 1;
    for (int i = 0; i < list.count; i++) {
        if (services[i].ready_fd >= 0) p[n++] = (struct pollfd){ .fd = services[i].ready_fd, .events = POLLIN };
    }
    if (requests) p[n++] = (struct pollfd){ .fd = listener, .events = POLLIN };
    for (int i = 0; requests && i < MAX_CLIENTS; i++) {
        if (clients[i].channel >= 0) p[n++] = (struct pollfd){ .fd = clients[i].channel, .events = POLLIN };
    }
    if (poll(p, (nfds_t)n, ms) > 0 && p[0].revents) while (read(wake[0], bytes, sizeof(bytes)) > 0) { }
    for (int i = 0; i < list.count; i++) hear_service(&services[i]);
}

/* Somebody asks for it, or the machine starts: it and all it needs should
   run, also those that we had given up on. step() does it. */
static void want(int i) {
    for (int n = 0; n < list.count; n++) {
        struct service *s = &services[n];
        if (n != i && !(list.lines[i].needs_all & bit(n))) continue;
        s->wanted = true;
        if (s->pid || (n != i && is_ready(n))) continue;
        s->ends = 0;
        s->state = list.lines[n].broken ? FAILED : WAITING;
    }
}

/* With the machine: all but the manual ones, and in recovery mode neither the
   desktop's nor what needs one of those. */
static void want_at_start(bool desktop) {
    for (int i = 0; i < list.count; i++) {
        const struct service_line *line = &list.lines[i];
        bool wanted = line->when != WHEN_MANUAL && (desktop || line->when != WHEN_DESKTOP);
        for (int n = 0; wanted && !desktop && n < list.count; n++) {
            if ((line->needs_all & bit(n)) && list.lines[n].when == WHEN_DESKTOP) wanted = false;
        }
        if (wanted) want(i);
    }
}

/* Read /etc/services again. Nothing stops by that, and only what had failed
   starts. If something runs that the new list does not have, or not without
   another service, then the old list stays. 0 or an errno value, with the reason in `why`. */
static int reload(char *why, size_t size) {
    static struct service_list next;
    struct service moved[MAX_SERVICES];
    if (!read_services(&next)) {
        snprintf(why, size, "cannot read %s", SERVICES_FILE);
        return EIO;
    }
    for (int i = 0; i < next.count; i++) {
        int was = service_list_find(&list, next.lines[i].name);
        moved[i] = was >= 0 ? services[was] : (struct service){ .ready_fd = -1 };
        /* A wanted one may start now that its line is right, or not any more. */
        if (moved[i].pid || !moved[i].wanted) continue;
        if (next.lines[i].broken) {
            moved[i].state = FAILED;
        } else if (moved[i].state == FAILED) {
            moved[i].state = WAITING;
            moved[i].ends = 0;
        }
    }
    for (int i = 0; i < list.count; i++) {
        if (services[i].pid && service_list_find(&next, list.lines[i].name) < 0) {
            snprintf(why, size, "%s runs, and is not in the new list: stop it first", list.lines[i].name);
            return EBUSY;
        }
    }
    for (int i = 0; i < next.count; i++) {
        if (moved[i].pid == 0) continue;
        bool may_run = !next.lines[i].broken;
        for (int n = 0; n < next.count; n++) {
            bool ready = moved[n].state == RUNNING || (moved[n].state == ENDED && next.lines[n].ready == READY_END);
            if ((next.lines[i].needs & bit(n)) && !ready) may_run = false;
        }
        if (may_run) continue;
        snprintf(why, size, "%s runs without what it needs now: stop it first", next.lines[i].name);
        return EBUSY;
    }
    /* Whoever waits for one means that one, not its place. */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->channel >= 0 && c->service >= 0) c->service = service_list_find(&next, list.lines[c->service].name);
    }
    list = next;
    memcpy(services, moved, sizeof(services));
    return 0;
}

static void power_down(bool restart) {
    fprintf(stderr, "init: ending every service\n");
    reboot(restart ? RB_SOON_RESTART : RB_SOON_OFF);            /* a picture when the desktop is gone, no text */
    for (int i = 0; i < list.count; i++) services[i].wanted = false;
    for (;;) {
        collect_children();
        while (step()) { }
        bool all_ended = true;
        for (int i = 0; i < list.count; i++) if (services[i].pid) all_ended = false;
        if (all_ended) break;
        wait_for_something(false, next_step());
    }
    reboot(restart ? RB_AUTOBOOT : RB_POWER_OFF);               /* syncs the disks */
    fprintf(stderr, "init: the machine did not %s: %s\n", restart ? "restart" : "switch off", strerror(errno));
}

/* The machine sleeps until somebody wakes it. The clocks go on, but no program
   ran: that time does not count for how long one may take. */
static void sleep_now(void) {
    int64_t before = now_ms();
    if (reboot(RB_SLEEP) < 0) fprintf(stderr, "init: the machine did not sleep: %s\n", strerror(errno));
    int64_t slept = now_ms() - before;
    for (int i = 0; i < list.count; i++) {
        services[i].started += slept;
        services[i].next += slept;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].since += slept;
}

/* ---- Requests ---------------------------------------------------------------------------- */

static const char *const state_names[] = {
    "stopped", "waiting", "starting", "running", "stopping", "starting again", "done", "failed",
};

static void send_line(int client, int i) {
    const struct service *s = &services[i];
    struct init_message m = { .type = INIT_LINE };
    char more[48] = "";
    int first = s->state == WAITING ? waits_for(i) : -1;
    if (s->pid) snprintf(more, sizeof(more), ", process %d", (int)s->pid);
    else if (first >= 0) snprintf(more, sizeof(more), " for %s", list.lines[first].name);
    snprintf(m.text, sizeof(m.text), "  %-10s %-8s %s%s", list.lines[i].name,
             service_when_name(list.lines[i].when), state_names[s->state], more);
    channel_send(client, &m, sizeof(m), -1);
}

static void answer(int client, int error, const char *why) {
    struct init_message done = { .type = INIT_DONE, .error = error };
    snprintf(done.text, sizeof(done.text), "%s", why);
    channel_send(client, &done, sizeof(done), -1);
}

/* It waits for a service to start or stop. True if it is answered now. */
static bool answer_if_settled(const struct client *c) {
    if (c->service < 0) {
        answer(c->channel, ENOENT, "it is not in " SERVICES_FILE " any more");
        return true;
    }
    int i = c->service, need = hopeless_need(i);
    const struct service *s = &services[i];
    const char *name = list.lines[i].name;
    char why[sizeof(((struct init_message *)0)->text)];
    if (c->asked == INIT_STOP_SERVICE) {
        if (s->pid && !s->wanted) return false;
        answer(c->channel, 0, "");
        return true;
    }
    if (is_ready(i)) {
        answer(c->channel, 0, "");
        return true;
    }
    if (!s->wanted) snprintf(why, sizeof(why), "%s was stopped before it was ready", name);
    else if (s->state == FAILED) snprintf(why, sizeof(why), "%s cannot start: init's messages say why", name);
    else if (s->state == AGAIN) snprintf(why, sizeof(why), "%s failed: init tries it again", name);
    else if (s->state == ENDED) snprintf(why, sizeof(why), "%s ended before it was ready", name);
    else if (s->state == WAITING && need >= 0) {
        snprintf(why, sizeof(why), "%s needs %s (%s)", name, list.lines[need].name, state_names[services[need].state]);
    } else return false;
    answer(c->channel, EIO, why);
    return true;
}

/* The client's one request. False if it has not sent it yet, or if it has to
   wait for the answer. */
static bool handle_request(struct client *c) {
    struct init_message m;
    int client = c->channel;
    ssize_t n = channel_receive(client, &m, sizeof(m), NULL);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
    if (n != sizeof(m) || c->asked) return true;            /* it went away, or says too much */
    m.name[sizeof(m.name) - 1] = m.text[sizeof(m.text) - 1] = '\0';
    if (m.type == INIT_LIST) {
        for (int i = 0; i < list.count; i++) send_line(client, i);
        answer(client, 0, "");
        return true;
    }
    if (!c->trusted) {
        answer(client, EPERM, "");
        return true;
    }
    if (m.type == INIT_RESTART_MACHINE || m.type == INIT_POWER_OFF) {
        power = m.type == INIT_RESTART_MACHINE ? SIGUSR1 : SIGUSR2;
        answer(client, 0, "");
        return true;
    }
    if (m.type == INIT_SLEEP) {
        sleep_asked = true;
        answer(client, 0, "");
        return true;
    }
    if (m.type == INIT_RELOAD) {
        char why[sizeof(m.text)] = "";
        int error = reload(why, sizeof(why));
        answer(client, error, why);
        return true;
    }
    if (m.type != INIT_START_SERVICE && m.type != INIT_STOP_SERVICE) {
        answer(client, EINVAL, "");
        return true;
    }
    int i = service_list_find(&list, m.name);
    if (i < 0) {
        answer(client, ENOENT, "");
        return true;
    }
    struct service *s = &services[i];
    if (m.type == INIT_STOP_SERVICE) {
        s->wanted = false;
        s->ends = 0;
    } else if (s->wanted && (s->state == RUNNING || s->state == STARTING)) {
        answer(client, EBUSY, "");
        return true;
    } else {
        memcpy(s->argument, m.text, sizeof(s->argument));
        want(i);
    }
    c->asked = (enum init_message_type)m.type;
    c->service = i;
    return false;                                           /* step() comes first */
}

static void drop_client(struct client *c) {
    close(c->channel);
    c->channel = -1;
}

/* A new client. If there is no room, one goes that does not say anything: the
   oldest, but nobody else's program can drive out root's. */
static void add_client(int channel) {
    struct channel_peer who;
    bool trusted = channel_peer(channel, &who) == 0 && (who.caps & CAP_SERVICES);
    struct client *place = NULL;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->channel < 0) {
            place = c;
            break;
        }
        if (c->trusted && !trusted) continue;
        if (place == NULL || c->trusted < place->trusted ||
            (c->trusted == place->trusted && c->since < place->since)) place = c;
    }
    if (place == NULL || fcntl(channel, F_SETFL, O_NONBLOCK) < 0) {
        close(channel);
        return;
    }
    if (place->channel >= 0) drop_client(place);
    *place = (struct client){ .channel = channel, .since = now_ms(), .trusted = trusted, .service = -1 };
}

/* Take new clients, and do what they ask. Nobody can keep us here: one that
   says nothing only has its place, and those still to come wait for the next turn. */
static void handle_clients(void) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        int channel = channel_accept(listener);
        if (channel < 0) break;
        add_client(channel);
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->channel < 0) continue;
        if (handle_request(c) || (!c->asked && now_ms() - c->since > CLIENT_MS)) drop_client(c);
    }
}

int main(int argc, char **argv) {
    bool desktop = argc > 1 && strcmp(argv[1], "desktop") == 0;
    if (geteuid() != 0) {
        fprintf(stderr, "init: only root can run this\n");
        return 1;
    }
    /* The name is also what keeps a second init away. */
    listener = channel_listen(INIT_CHANNEL);
    if (listener < 0 || pipe2(wake, O_CLOEXEC | O_NONBLOCK) < 0) {
        fprintf(stderr, errno == EADDRINUSE ? "init: it runs already\n" : "init: cannot start: %s\n", strerror(errno));
        return 1;
    }
    fcntl(listener, F_SETFL, O_NONBLOCK);
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].channel = -1;
    signal(SIGCHLD, on_signal);
    signal(SIGUSR1, on_signal);
    signal(SIGUSR2, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    for (int i = 0; i < MAX_SERVICES; i++) services[i].ready_fd = -1;
    read_services(&list);
    want_at_start(desktop);
    for (;;) {
        collect_children();
        if (power) {
            power_down(power == SIGUSR1);
            power = 0;                          /* still here: go on, so that `service` works */
        }
        if (sleep_asked) {
            sleep_asked = false;
            sleep_now();
        }
        while (step()) { }
        int wait = next_step();
        for (int i = 0; i < MAX_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->channel < 0) continue;
            if (c->asked) {
                if (answer_if_settled(c)) drop_client(c);
                continue;
            }
            int64_t left = c->since + CLIENT_MS + 1 - now_ms();
            if (wait < 0 || left < wait) wait = left > 0 ? (int)left : 0;
        }
        wait_for_something(true, wait);
        handle_clients();
    }
}
