/* init [desktop]: the first program. The kernel starts it when the disks
   and the network are ready. It starts the services in /etc/services,
   starts the ones that crash again, and ends them all before the machine
   goes off. `service` and `shutdown` ask it to do things (lib/service.h);
   the kernel sends SIGUSR1 to restart the machine and SIGUSR2 to switch it
   off (the power button).

   One line of /etc/services: NAME = WHEN PROGRAM [ARGUMENTS]
     WHEN  boot      start it with the machine
           desktop   the same, but not in recovery mode
           manual    only when `service start NAME` asks                    */
#include "libc.h"
#include "poll.h"
#include "service.h"
#include "sys/reboot.h"

#define SERVICES_FILE "/etc/services"
#define MAX_SERVICES  12            /* a program may have 16 children */
#define MAX_ARGS      16
#define STOP_MS       8000          /* from SIGTERM to SIGKILL */
#define QUICK_MS      60000         /* this many ends, this close together, and we give up: */
#define QUICK_ENDS    5
#define MAX_CLIENTS   8             /* that have connected, and not said what they want yet */
#define CLIENT_MS     1000          /* so long we wait for that */

enum state { STOPPED, RUNNING, WAITING, ENDED, FAILED };

struct service {
    char name[32];
    char when[12];
    char command[128];
    char argument[88];              /* from `service start NAME ARGUMENT` */
    enum state state;
    pid_t pid;                      /* RUNNING */
    int64_t started, start_at;      /* start_at: WAITING, to start it again */
    int ends;                       /* how often it ended too soon, in a row */
    int status;                     /* how it ended last */
};

static struct service services[MAX_SERVICES];
static int service_count;
static int listener = -1;
static struct client {
    int channel;                    /* -1: a free entry */
    int64_t since;
    bool trusted;                   /* root, with every right */
} clients[MAX_CLIENTS];
static int wake[2];                 /* a pipe: signal handlers end poll with it */
static volatile sig_atomic_t power; /* 0, SIGUSR1 (restart) or SIGUSR2 (off) */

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

/* ---- /etc/services ----------------------------------------------------------------- */

static struct service *find(const char *name) {
    for (int i = 0; i < service_count; i++) if (strcmp(services[i].name, name) == 0) return &services[i];
    return NULL;
}

static void load_services(void) {
    char line[256];
    FILE *f = fopen(SERVICES_FILE, "re");
    if (f == NULL) {
        fprintf(stderr, "init: %s: %s\n", SERVICES_FILE, strerror(errno));
        return;
    }
    for (int number = 1; fgets(line, sizeof(line), f); number++) {
        struct service s = { 0 };
        char first = line[strspn(line, " \t\n")];
        if (first == '\0' || first == '#') continue;
        bool ok = sscanf(line, " %31[^ =\t] = %11s %127[^\n]", s.name, s.when, s.command) == 3 &&
                  (strcmp(s.when, "boot") == 0 || strcmp(s.when, "desktop") == 0 || strcmp(s.when, "manual") == 0);
        if (!ok || find(s.name) || service_count == MAX_SERVICES) {
            fprintf(stderr, "init: %s line %d: %s\n", SERVICES_FILE, number,
                    !ok ? "not NAME = boot|desktop|manual PROGRAM" : "one too many");
            continue;
        }
        services[service_count++] = s;
    }
    fclose(f);
}

/* ---- Starting and stopping ------------------------------------------------------------ */

static void run_service(const struct service *s) {
    char text[sizeof(s->command)], *args[MAX_ARGS + 2], *next;
    int n = 0;
    snprintf(text, sizeof(text), "%s", s->command);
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
    execv(args[0], args);
    fprintf(stderr, "init: %s: %s: %s\n", s->name, args[0], strerror(errno));
    _exit(127);
}

static bool start_service(struct service *s) {
    pid_t pid = fork();
    if (pid == 0) run_service(s);
    if (pid < 0) {
        fprintf(stderr, "init: cannot start %s: %s\n", s->name, strerror(errno));
        s->state = FAILED;
        return false;
    }
    s->pid = pid;
    s->state = RUNNING;
    s->started = now_ms();
    return true;
}

/* One has ended by itself: done if it says so (exit code 0), and otherwise
   it starts again, each time a little later. */
static void ended(struct service *s, int status) {
    s->status = status;
    s->pid = 0;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        s->state = ENDED;
        return;
    }
    char how[64];
    if (WIFSIGNALED(status)) snprintf(how, sizeof(how), "%s", strsignal(WTERMSIG(status)));
    else snprintf(how, sizeof(how), "exit code %d", WEXITSTATUS(status));
    s->ends = now_ms() - s->started < QUICK_MS ? s->ends + 1 : 1;
    if (s->ends >= QUICK_ENDS || (WIFEXITED(status) && WEXITSTATUS(status) == 127)) {
        fprintf(stderr, "init: %s ended (%s), and is not started again\n", s->name, how);
        s->state = FAILED;
        return;
    }
    fprintf(stderr, "init: %s ended (%s): starting it again\n", s->name, how);
    s->state = WAITING;
    s->start_at = now_ms() + 250 * s->ends * s->ends;
}

static void collect_children(void) {
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < service_count; i++) {
            if (services[i].state == RUNNING && services[i].pid == pid) ended(&services[i], status);
        }
    }
}

/* Wait for a signal, a client (if `requests`), or `ms`. */
static void wait_for_something(bool requests, int ms) {
    struct pollfd p[2 + MAX_CLIENTS] = { { .fd = wake[0], .events = POLLIN }, { .fd = listener, .events = POLLIN } };
    char bytes[64];
    int n = requests ? 2 : 1;
    for (int i = 0; requests && i < MAX_CLIENTS; i++) {
        if (clients[i].channel >= 0) p[n++] = (struct pollfd){ .fd = clients[i].channel, .events = POLLIN };
    }
    if (poll(p, (nfds_t)n, ms) > 0 && p[0].revents) while (read(wake[0], bytes, sizeof(bytes)) > 0) { }
}

static void stop_service(struct service *s) {
    if (s->state == RUNNING) {
        pid_t pid = s->pid;
        int64_t give_up = now_ms() + STOP_MS;
        kill(pid, SIGTERM);
        for (bool killed = false; ; ) {
            if (waitpid(pid, &s->status, WNOHANG) != 0) break;      /* it ended */
            int64_t left = give_up - now_ms();
            if (left <= 0 && !killed) {
                fprintf(stderr, "init: %s does not end: killing it\n", s->name);
                kill(pid, SIGKILL);
                killed = true;
            }
            wait_for_something(false, left > 0 ? (int)left : 100);
        }
        s->pid = 0;
    }
    s->state = STOPPED;
    s->ends = 0;
}

static void power_down(bool restart) {
    fprintf(stderr, "init: ending every service\n");
    reboot(restart ? RB_SOON_RESTART : RB_SOON_OFF);            /* a picture when the desktop is gone, no text */
    for (int i = service_count - 1; i >= 0; i--) stop_service(&services[i]);
    reboot(restart ? RB_AUTOBOOT : RB_POWER_OFF);               /* syncs the disks */
    fprintf(stderr, "init: the machine did not %s: %s\n", restart ? "restart" : "switch off", strerror(errno));
}

/* ---- Requests ---------------------------------------------------------------------------- */

static void send_line(int client, const struct service *s) {
    static const char *const names[] = { "stopped", "running", "starting again", "done", "failed" };
    struct init_message m = { .type = INIT_LINE };
    char pid[24] = "";
    if (s->state == RUNNING) snprintf(pid, sizeof(pid), ", process %d", (int)s->pid);
    snprintf(m.text, sizeof(m.text), "  %-10s %-8s %s%s", s->name, s->when, names[s->state], pid);
    channel_send(client, &m, sizeof(m), -1);
}

/* The client's one request. False if it has not sent it yet. */
static bool handle_request(int client, bool trusted) {
    struct init_message m;
    ssize_t n = channel_receive(client, &m, sizeof(m), NULL);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
    if (n != sizeof(m)) return true;
    m.name[sizeof(m.name) - 1] = m.text[sizeof(m.text) - 1] = '\0';
    struct service *s = find(m.name);
    struct init_message done = { .type = INIT_DONE };
    if (m.type == INIT_LIST) {
        for (int i = 0; i < service_count; i++) send_line(client, &services[i]);
    } else if (!trusted) {
        done.error = EPERM;
    } else if (m.type == INIT_RESTART_MACHINE || m.type == INIT_POWER_OFF) {
        power = m.type == INIT_RESTART_MACHINE ? SIGUSR1 : SIGUSR2;
    } else if (m.type != INIT_START_SERVICE && m.type != INIT_STOP_SERVICE) {
        done.error = EINVAL;
    } else if (s == NULL) {
        done.error = ENOENT;
    } else if (m.type == INIT_STOP_SERVICE) {
        stop_service(s);
    } else if (s->state == RUNNING) {
        done.error = EBUSY;
    } else {
        memcpy(s->argument, m.text, sizeof(s->argument));
        s->ends = 0;
        if (!start_service(s)) done.error = EAGAIN;
    }
    channel_send(client, &done, sizeof(done), -1);
    return true;
}

static void drop_client(struct client *c) {
    close(c->channel);
    c->channel = -1;
}

/* A new client. If there is no room, one goes that does not say anything: the
   oldest, but nobody else's program can drive out root's. */
static void add_client(int channel) {
    struct channel_peer who;
    bool trusted = channel_peer(channel, &who) == 0 && who.uid == 0 && !who.denied;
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
    *place = (struct client){ .channel = channel, .since = now_ms(), .trusted = trusted };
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
        if (handle_request(c->channel, c->trusted) || now_ms() - c->since > CLIENT_MS) drop_client(c);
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
    load_services();
    for (int i = 0; i < service_count; i++) {
        const char *when = services[i].when;
        if (strcmp(when, "boot") == 0 || (desktop && strcmp(when, "desktop") == 0)) start_service(&services[i]);
    }
    for (;;) {
        collect_children();
        if (power) {
            power_down(power == SIGUSR1);
            power = 0;                          /* still here: go on, so that `service` works */
        }
        int64_t now = now_ms();
        int wait = -1;
        for (int i = 0; i < service_count; i++) {
            struct service *s = &services[i];
            if (s->state == WAITING && now >= s->start_at) start_service(s);
            if (s->state == WAITING && (wait < 0 || s->start_at - now < wait)) wait = (int)(s->start_at - now);
        }
        for (int i = 0; i < MAX_CLIENTS; i++) {
            int64_t left = clients[i].since + CLIENT_MS + 1 - now;
            if (clients[i].channel >= 0 && (wait < 0 || left < wait)) wait = left > 0 ? (int)left : 0;
        }
        wait_for_something(true, wait);
        handle_clients();
    }
}
