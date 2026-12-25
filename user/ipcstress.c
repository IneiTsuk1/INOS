/* ipcstress [SECONDS [SEED]]: many programs that talk to each other at once, to
   find what one at a time does not: messages lost, mixed up or twice,
   wake-ups that never come, and memory that is not given back. Channels,
   pipes and shared memory. displaytest and posixtest check what each call
   does; this checks that it goes on being true when it is busy.

   Each check has its share of SECONDS (10). It prints a line for each, and the
   seed, which gives the same choices again (not the same timing). Exit code 0:
   all is well. Run it as root: it also checks that others cannot keep init busy. */
#include "libc.h"
#include "poll.h"
#include "service.h"
#include "stddef.h"
#include "sys/mman.h"

#define NAME       "/ipcstress"
#define CLIENTS    6
#define STUCK_MS   5000             /* nothing for so long: a wake-up was lost */
#define LEAK_LIMIT_KB 1024

static int failures;
static uint64_t state;

static uint64_t next(void) {                    /* xorshift64* */
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    return state * 0x2545F4914F6CDD1Dull;
}

static int below(int n) {
    return (int)(next() >> 33) % n;
}

static void check(const char *what, bool ok) {
    printf("ipcstress: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

/* A child, with random numbers of its own. */
static pid_t start(void) {
    uint64_t seed = next();
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) state = seed ? seed : 1;
    return pid;
}

static bool ended_well(pid_t pid) {
    int status;
    pid_t got;
    do got = waitpid(pid, &status, 0); while (got < 0 && errno == EINTR);
    return got == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool ready(int fd, int events, int ms) {
    struct pollfd p = { .fd = fd, .events = (short)events };
    return poll(&p, 1, ms) == 1;
}

/* ---- Messages ------------------------------------------------------------------ */

struct message {
    uint32_t from, number;          /* who sent it, and which of theirs it is */
    uint32_t length, sum;
    uint8_t data[CHANNEL_MESSAGE_MAX - 16];
};
#define HEADER offsetof(struct message, data)

static uint32_t sum_of(const uint8_t *data, uint32_t length, uint32_t start) {
    for (uint32_t i = 0; i < length; i++) start = start * 31 + data[i];
    return start;
}

/* The size of the message. */
static size_t fill_message(struct message *m, uint32_t from, uint32_t number) {
    m->from = from;
    m->number = number;
    m->length = (uint32_t)below(8) ? (uint32_t)below(200) : (uint32_t)below(sizeof(m->data) + 1);
    memset(m->data, (int)(number + from), m->length);
    if (m->length) m->data[below((int)m->length)] ^= 0x5A;
    m->sum = sum_of(m->data, m->length, number);
    return HEADER + m->length;
}

static bool is_whole(const struct message *m, ssize_t size) {
    return size >= (ssize_t)HEADER && (size_t)size == HEADER + m->length &&
           m->sum == sum_of(m->data, m->length, m->number);
}

/* Shared memory with `value` in it and no name: a descriptor. */
static int make_memory(uint32_t value) {
    static int made;
    char name[32];
    snprintf(name, sizeof(name), "/ipcstress-%d-%d", (int)getpid(), made++);
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    shm_unlink(name);
    uint32_t *p = ftruncate(fd, 4096) == 0 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (p == MAP_FAILED) {
        close(fd);
        return -1;
    }
    *p = value;
    munmap(p, 4096);
    return fd;
}

static bool memory_holds(int fd, uint32_t value) {
    uint32_t *p = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) return false;
    bool right = *p == value;
    munmap(p, 4096);
    return right;
}

/* A client sends until its time is over, some with memory; the server answers
   each with its number. As many as fit are on their way at once. */
static int busy_client(uint32_t me, uint64_t end) {
    struct message m, answer;
    uint32_t sent = 0, answered = 0;
    int server = channel_connect(NAME);
    if (server < 0) return 10;
    while (uptime() < end || answered < sent) {
        bool more = uptime() < end && sent - answered < 50;
        if (more) {
            size_t size = fill_message(&m, me, sent);
            int fd = below(10) == 0 ? make_memory(sent) : -1;
            ssize_t n = channel_send(server, &m, size, fd);
            if (fd >= 0) close(fd);
            if (n != (ssize_t)size) return 11;
            sent++;
        }
        while (answered < sent && ready(server, POLLIN, more ? 0 : STUCK_MS)) {
            if (channel_receive(server, &answer, sizeof(answer), NULL) != (ssize_t)HEADER) return 12;
            if (answer.from != me || answer.number != answered) return 13;      /* lost, twice, or another's */
            answered++;
            if (!more) break;
        }
        if (!more && answered < sent && !ready(server, POLLIN, STUCK_MS)) return 14;
    }
    return 0;
}

static void many_clients(uint64_t ms) {
    int listener = channel_listen(NAME), channels[CLIENTS], count = 0, open = 0;
    uint32_t expected[CLIENTS] = { 0 }, total = 0, memories = 0;
    pid_t pids[CLIENTS];
    uint64_t end = uptime() + ms;
    bool whole = true, in_order = true, memory = true, awake = true, sent = true;
    for (int i = 0; i < CLIENTS; i++) {
        pids[i] = start();
        if (pids[i] == 0) {
            close(listener);
            _exit(busy_client((uint32_t)i, end));
        }
    }
    static struct message m;
    while (count < CLIENTS || open > 0) {
        struct pollfd fds[CLIENTS + 1];
        int n = 0;
        for (int i = 0; i < count; i++) fds[n++] = (struct pollfd){ .fd = channels[i], .events = POLLIN };
        if (count < CLIENTS) fds[n++] = (struct pollfd){ .fd = listener, .events = POLLIN };
        if (poll(fds, (unsigned)n, STUCK_MS) <= 0) {
            awake = false;
            break;
        }
        int before = count;
        if (count < CLIENTS && fds[n - 1].revents) {
            channels[count] = channel_accept(listener);
            if (channels[count] >= 0) {
                count++;
                open++;
            }
        }
        for (int i = 0; i < before; i++) {
            if (channels[i] < 0 || !fds[i].revents) continue;
            int fd = -1;
            ssize_t size = channel_receive(channels[i], &m, sizeof(m), &fd);
            if (size <= 0) {                    /* that client is done */
                close(channels[i]);
                channels[i] = -1;
                open--;
                continue;
            }
            if (!is_whole(&m, size) || m.from >= CLIENTS) {
                whole = false;
                if (fd >= 0) close(fd);
                continue;
            }
            if (m.number != expected[m.from]++) in_order = false;
            if (fd >= 0) {
                memories++;
                if (!memory_holds(fd, m.number)) memory = false;
                close(fd);
            }
            if (channel_send(channels[i], &m, HEADER, -1) != (ssize_t)HEADER) sent = false;
            total++;
        }
    }
    for (int i = 0; i < count; i++) if (channels[i] >= 0) close(channels[i]);
    close(listener);
    bool well = true;
    for (int i = 0; i < CLIENTS; i++) if (!ended_well(pids[i])) well = false;
    printf("ipcstress: %u messages of %d programs, %u with memory\n", total, CLIENTS, memories);
    check("every message arrives whole", whole && total > 0);
    check("in order, none lost and none twice", in_order && sent && well);
    check("with its memory", memory && memories > 0);
    check("and nobody waits for ever", awake);
}

/* ---- Programs that are killed in the middle --------------------------------------- */

static void killed_clients(uint64_t ms) {
    int listener = channel_listen(NAME), rounds = 0;
    uint64_t end = uptime() + ms;
    bool noticed = true, whole = true;
    static struct message m;
    while (uptime() < end && noticed) {
        pid_t pid = start();
        if (pid == 0) {
            int server = channel_connect(NAME);
            for (uint32_t i = 0; ; i++) {       /* full soon: it waits in channel_send */
                size_t size = fill_message(&m, 0, i);
                int fd = below(4) == 0 ? make_memory(i) : -1;
                if (channel_send(server, &m, size, fd) < 0) _exit(1);
                if (fd >= 0) close(fd);
            }
        }
        int client = ready(listener, POLLIN, STUCK_MS) ? channel_accept(listener) : -1;
        int reads = below(100);
        for (int i = 0; i < reads && client >= 0; i++) {
            ssize_t size = channel_receive(client, &m, sizeof(m), NULL);
            if (!is_whole(&m, size)) whole = false;
        }
        usleep((unsigned)below(3000));
        kill(pid, SIGKILL);
        bool gone = false;                      /* what it sent is there still, then the end */
        while (client >= 0 && !gone && ready(client, POLLIN, STUCK_MS)) {
            ssize_t size = channel_receive(client, &m, sizeof(m), NULL);
            gone = size == 0;
            if (!gone && !is_whole(&m, size)) whole = false;
        }
        if (!gone) noticed = false;
        if (client >= 0) close(client);
        waitpid(pid, NULL, 0);
        rounds++;
    }
    close(listener);
    printf("ipcstress: %d programs killed while they sent\n", rounds);
    check("the other end is told each time", noticed && rounds > 0);
    check("and no message is cut", whole);
}

/* ---- Threads that share a channel ---------------------------------------------------- */

#define THREADS 3
static int from_threads, to_threads;
static uint64_t threads_end;
static uint32_t thread_sent[THREADS];
static uint32_t thread_got[THREADS];            /* per sender */
static volatile int thread_errors;

static void *send_many(void *arg) {
    uint32_t me = (uint32_t)(uintptr_t)arg;
    uint32_t text[2] = { me, 0 };
    while (uptime() < threads_end) {
        if (channel_send(from_threads, text, sizeof(text), -1) != sizeof(text)) {
            __atomic_add_fetch(&thread_errors, 1, __ATOMIC_SEQ_CST);
            break;
        }
        text[1]++;
    }
    thread_sent[me] = text[1];
    return NULL;
}

static void *receive_many(void *arg) {
    (void)arg;
    uint32_t text[2], last[THREADS];
    memset(last, 0xFF, sizeof(last));
    ssize_t n;
    while ((n = channel_receive(to_threads, text, sizeof(text), NULL)) == sizeof(text)) {
        /* Several receive: each sees a part, but a sender's still in order. */
        if (text[0] >= THREADS || (last[text[0]] != UINT32_MAX && text[1] <= last[text[0]])) break;
        last[text[0]] = text[1];
        __atomic_add_fetch(&thread_got[text[0]], 1, __ATOMIC_SEQ_CST);
    }
    if (n != 0) __atomic_add_fetch(&thread_errors, 1, __ATOMIC_SEQ_CST);
    return NULL;
}

static void many_threads(uint64_t ms) {
    pthread_t senders[THREADS], receivers[THREADS];
    int listener = channel_listen(NAME);
    from_threads = channel_connect(NAME);
    to_threads = channel_accept(listener);
    threads_end = uptime() + ms;
    bool made = true;
    for (int i = 0; i < THREADS; i++) {
        made &= pthread_create(&receivers[i], NULL, receive_many, NULL) == 0;
        made &= pthread_create(&senders[i], NULL, send_many, (void *)(uintptr_t)i) == 0;
    }
    if (!made) {
        check("start the threads", false);
        exit(1);
    }
    for (int i = 0; i < THREADS; i++) pthread_join(senders[i], NULL);
    close(from_threads);                        /* the receivers get the rest, and then the end */
    for (int i = 0; i < THREADS; i++) pthread_join(receivers[i], NULL);
    close(to_threads);
    close(listener);
    uint32_t total = 0;
    bool all = thread_errors == 0;
    for (int i = 0; i < THREADS; i++) {
        total += thread_got[i];
        if (thread_got[i] != thread_sent[i]) all = false;
    }
    printf("ipcstress: %u messages between %d threads and %d\n", total, THREADS, THREADS);
    check("threads can share a channel", all && total > 0);
}

/* ---- Signals ------------------------------------------------------------------------- */

static volatile sig_atomic_t signals;

static void on_signal(int sig) {
    (void)sig;
    signals++;
}

/* Both ends wait a lot and are interrupted all the time. A call that says EINTR
   has done nothing, so the kernel makes it again (the sender's, SA_RESTART) or we
   do (the receiver's): no message may be lost, or arrive twice. */
static void interrupted(uint64_t ms) {
    int listener = channel_listen(NAME);
    uint64_t end = uptime() + ms;
    pid_t sender = start();
    if (sender == 0) {
        signal(SIGUSR1, on_signal);             /* with SA_RESTART: its calls never say EINTR */
        int server = channel_connect(NAME);
        close(listener);
        uint32_t number = 0;
        while (uptime() < end) {
            if (channel_send(server, &number, sizeof(number), -1) == sizeof(number)) number++;
            else _exit(1);
        }
        _exit(signals > 0 ? 0 : 2);
    }
    struct sigaction act = { on_signal, 0, 0 };
    sigaction(SIGUSR1, &act, NULL);
    int client = channel_accept(listener);
    pid_t me = getpid(), pest = start();
    if (pest == 0) {
        close(client);
        while (uptime() < end) {
            kill(below(2) ? sender : me, SIGUSR1);
            if (below(4) == 0) usleep((unsigned)below(300));
        }
        _exit(0);
    }
    uint32_t number, expected = 0, again = 0;
    bool right = true;
    for (;;) {
        if (below(200) == 0) usleep(1000);      /* so that the sender has to wait too */
        ssize_t n = channel_receive(client, &number, sizeof(number), NULL);
        if (n < 0 && errno == EINTR) {
            again++;
            continue;
        }
        if (n <= 0) {
            right &= n == 0;
            break;
        }
        if (number != expected++) right = false;
    }
    bool well = ended_well(pest);
    well = ended_well(sender) && well;
    signal(SIGUSR1, SIG_DFL);
    close(client);
    close(listener);
    printf("ipcstress: %u messages with %d signals here, %u of them in the middle of a call\n", expected, (int)signals, again);
    check("a signal loses no message, and sends none twice", right && well && expected > 0);
}

/* ---- To and fro: a lost wake-up shows as a long wait ------------------------------------- */

static void to_and_fro(uint64_t ms) {
    int listener = channel_listen(NAME);
    uint64_t end = uptime() + ms;
    pid_t pids[4];
    for (int i = 0; i < 4; i++) {
        pids[i] = start();
        if (pids[i] != 0) continue;
        int a = channel_connect(NAME);
        uint32_t ball = 0, back;
        while (uptime() < end) {
            if (channel_send(a, &ball, sizeof(ball), -1) != sizeof(ball) || !ready(a, POLLIN, STUCK_MS) ||
                channel_receive(a, &back, sizeof(back), NULL) != sizeof(back) || back != ball + 1) _exit(1);
            ball = back + 1;
        }
        printf("ipcstress: %u times to and fro\n", ball / 2);
        _exit(ball > 0 ? 0 : 1);
    }
    pid_t servers[4];
    for (int i = 0; i < 4; i++) {               /* each has a server of its own, half of them with poll */
        int b = channel_accept(listener);
        servers[i] = start();
        if (servers[i] == 0) {
            uint32_t ball;
            for (;;) {
                if (i % 2 && !ready(b, POLLIN, STUCK_MS)) _exit(1);
                ssize_t n = channel_receive(b, &ball, sizeof(ball), NULL);
                if (n == 0) _exit(0);
                ball++;
                if (n != sizeof(ball) || channel_send(b, &ball, sizeof(ball), -1) != sizeof(ball)) _exit(1);
            }
        }
        close(b);
    }
    close(listener);
    bool well = true;
    for (int i = 0; i < 4; i++) {
        well &= ended_well(pids[i]);
        well &= ended_well(servers[i]);
    }
    check("no wake-up is lost", well);
}

/* ---- Names -------------------------------------------------------------------------------- */

#define NEVER_HAD_IT 4

/* All want the same name. Who has it connects to it, and must meet itself. */
static void one_name(uint64_t ms) {
    pid_t pids[4];
    uint64_t end = uptime() + ms;
    for (int i = 0; i < 4; i++) {
        pids[i] = start();
        if (pids[i] != 0) continue;
        int had = 0;
        while (uptime() < end) {
            int listener = channel_listen(NAME);
            if (listener < 0) {
                if (errno != EADDRINUSE) _exit(1);
                sched_yield();
                continue;
            }
            struct channel_peer who = { 0 };
            int a = channel_connect(NAME);
            if (a < 0 || channel_peer(a, &who) < 0 || who.pid != getpid()) _exit(2);
            if (below(2)) close(channel_accept(listener));      /* or it goes with the name */
            close(listener);
            if (channel_send(a, "x", 1, -1) != -1 || errno != EPIPE) _exit(3);
            close(a);
            had++;
        }
        _exit(had > 0 ? 0 : NEVER_HAD_IT);
    }
    /* On one CPU another may have it each time that one of them runs: no fault. */
    int had_it = 0, wrong = 0, status;
    for (int i = 0; i < 4; i++) {
        bool ended = waitpid(pids[i], &status, 0) == pids[i] && WIFEXITED(status);
        if (ended && WEXITSTATUS(status) == 0) had_it++;
        else if (!ended || WEXITSTATUS(status) != NEVER_HAD_IT) wrong++;
    }
    printf("ipcstress: %d of 4 programs had the name\n", had_it);
    check("a name is one program's at a time", had_it > 0 && wrong == 0);
}

/* ---- Pipes ------------------------------------------------------------------------------------ */

struct record {
    uint32_t from, number, sum;
    uint8_t data[180];                          /* not a power of two: it does not fit the pipe evenly */
};

/* POSIX: what is written with one write of up to PIPE_BUF bytes stays together. */
static void one_pipe(uint64_t ms) {
    int ends[2];
    pid_t pids[CLIENTS];
    uint64_t end = uptime() + ms;
    if (pipe(ends) < 0) {
        check("make a pipe", false);
        return;
    }
    for (int i = 0; i < CLIENTS; i++) {
        pids[i] = start();
        if (pids[i] != 0) continue;
        close(ends[0]);
        struct record r = { .from = (uint32_t)i };
        while (uptime() < end) {
            memset(r.data, (int)r.number, sizeof(r.data));
            r.sum = sum_of(r.data, sizeof(r.data), r.number * 7 + r.from);
            if (write(ends[1], &r, sizeof(r)) != sizeof(r)) _exit(1);
            r.number++;
        }
        _exit(0);
    }
    close(ends[1]);
    uint32_t expected[CLIENTS] = { 0 }, total = 0;
    struct record r;
    size_t have = 0;
    bool right = true;
    for (;;) {
        ssize_t n = read(ends[0], (uint8_t *)&r + have, sizeof(r) - have);
        if (n <= 0) break;
        have += (size_t)n;
        if (have < sizeof(r)) continue;
        have = 0;
        total++;
        if (r.from >= CLIENTS || r.sum != sum_of(r.data, sizeof(r.data), r.number * 7 + r.from) ||
            r.number != expected[r.from]++) {
            right = false;
            break;
        }
        if (below(5000) == 0) usleep(2000);     /* so that it fills up */
    }
    close(ends[0]);
    bool well = true;
    for (int i = 0; i < CLIENTS; i++) well &= ended_well(pids[i]) || !right;
    printf("ipcstress: %u records from %d programs through one pipe\n", total, CLIENTS);
    check("small writes to a pipe stay whole", right && well && have == 0 && total > 0);
}

/* A pipe that is nearly full takes a small write as a whole, or not at all. */
static void full_pipe(void) {
    int ends[2];
    static char block[PIPE_BUF];
    if (pipe2(ends, O_NONBLOCK) < 0) return check("make a pipe", false);
    ssize_t n;
    size_t in = 0;
    while ((n = write(ends[1], block, 1000)) == 1000) in += 1000;
    check("a full pipe takes nothing of a small write", n == -1 && errno == EAGAIN && in > PIPE_BUF);
    check("and poll says it has no room", !ready(ends[1], POLLOUT, 0));
    for (size_t left = PIPE_BUF; left > 0; left -= (size_t)n) if ((n = read(ends[0], block, left)) <= 0) break;
    check("until one fits", ready(ends[1], POLLOUT, 0) && write(ends[1], block, PIPE_BUF) == PIPE_BUF);
    close(ends[0]);
    close(ends[1]);
}

/* ---- Shared memory ------------------------------------------------------------------------------ */

static void shared_memory(uint64_t ms) {
    pid_t pids[4];
    uint64_t end = uptime() + ms;
    int fd = make_memory(0);
    uint32_t *all = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);    /* [0]: the sum; [1 ...]: each one's */
    if (fd < 0 || all == MAP_FAILED) return check("make shared memory", false);
    for (int i = 0; i < 4; i++) {
        pids[i] = start();
        if (pids[i] != 0) continue;
        while (uptime() < end) {
            uint32_t *mine = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (mine == MAP_FAILED) _exit(1);
            for (int n = 0; n < 1000; n++) __atomic_add_fetch(&mine[0], 1, __ATOMIC_SEQ_CST);
            mine[1 + i] += 1000;
            munmap(mine, 4096);
        }
        _exit(0);
    }
    bool well = true;
    for (int i = 0; i < 4; i++) well &= ended_well(pids[i]);
    check("programs count together in shared memory", well && all[0] > 0 && all[0] == all[1] + all[2] + all[3] + all[4]);
    munmap(all, 4096);
    close(fd);
}

/* ---- One file that many add to (a log) ------------------------------------------------ */

static void one_file(const char *path) {
    pid_t pids[4];
    uint32_t next_line[4] = { 0 }, from, number;
    char line[64];
    unlink(path);
    for (int i = 0; i < 4; i++) {
        pids[i] = start();
        if (pids[i] != 0) continue;
        int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);       /* each opens it itself */
        for (int n = 0; n < 50; n++) {
            int length = snprintf(line, sizeof(line), "%d %d\n", i, n);
            if (write(fd, line, (size_t)length) != length) _exit(1);
            if (below(4) == 0) sched_yield();
        }
        _exit(0);
    }
    bool well = true;
    for (int i = 0; i < 4; i++) well &= ended_well(pids[i]);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%u %u", &from, &number) != 2 || from > 3 || number != next_line[from]++) well = false;
    }
    if (f) fclose(f);
    unlink(path);
    snprintf(line, sizeof(line), "programs that add to %s lose nothing", path);
    check(line, well && next_line[0] + next_line[1] + next_line[2] + next_line[3] == 200);
}

/* ---- init, which everyone may ask for the list of services ----------------------------------------- */

static void busy_init(uint64_t ms) {
    if (init_request(INIT_LIST, "", "", NULL) < 0) {
        printf("ipcstress: init does not run: not checked\n");
        return;
    }
    pid_t pests[2];
    uint64_t end = uptime() + ms, worst = 0;
    for (int i = 0; i < 2; i++) {
        pests[i] = start();
        if (pests[i] != 0) continue;
        if (setgid(65534) < 0 || setuid(65534) < 0) _exit(1);
        int silent[20], n = 0;                  /* connect, and say nothing */
        memset(silent, 0xFF, sizeof(silent));
        for (;;) {
            if (silent[n] >= 0) close(silent[n]);
            silent[n] = channel_connect(INIT_CHANNEL);
            if (silent[n] < 0) usleep(1000);
            n = (n + 1) % 20;
        }
    }
    int asked = 0, answered = 0;
    while (uptime() < end) {
        uint64_t from = uptime();
        asked++;
        if (init_request(INIT_STOP_SERVICE, "nosuch", "", NULL) < 0 && errno == ENOENT) answered++;
        uint64_t took = uptime() - from;
        if (took > worst) worst = took;
        usleep(50000);
    }
    for (int i = 0; i < 2; i++) {
        kill(pests[i], SIGKILL);
        waitpid(pests[i], NULL, 0);
    }
    printf("ipcstress: init answered %d of %d, the slowest after %u ms\n", answered, asked, (unsigned)worst);
    check("programs that say nothing do not keep init from its work", answered == asked && worst < 1000);
}

/* ---- Everything ---------------------------------------------------------------------------------------- */

/* MemFree plus the CPUs' page caches, in KiB. */
static long free_kb(void) {
    char line[128];
    long total = 0, value;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f == NULL) return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemFree: %ld", &value) == 1 || sscanf(line, "PageCaches: %ld", &value) == 1) total += value;
    }
    fclose(f);
    return total;
}

static void everything(uint64_t ms) {
    many_clients(ms);
    killed_clients(ms);
    many_threads(ms);
    interrupted(ms);
    to_and_fro(ms);
    one_name(ms);
    one_pipe(ms);
    shared_memory(ms);
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    state = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
    if (state == 0) getrandom(&state, sizeof(state), 0);
    if (state == 0) state = 1;
    if (seconds < 1) seconds = 1;
    if (seconds > 600) seconds = 600;
    if (geteuid() != 0) {
        fprintf(stderr, "ipcstress: run it as root\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    printf("ipcstress: %d seconds, seed %lu\n", seconds, (unsigned long)state);
    uint64_t share = (uint64_t)seconds * 1000 / 10;
    /* A short round first: what the kernel makes once and keeps is not
       lost. */
    fflush(stdout);
    pid_t first = start();
    if (first == 0) {
        int null = open("/dev/null", O_WRONLY);
        dup2(null, 1);
        everything(50);
        _exit(0);
    }
    waitpid(first, NULL, 0);
    sleep(1);
    long before = free_kb();
    everything(share);
    sleep(1);                                   /* let the reaper free the last children */
    long lost = before - free_kb();
    printf("ipcstress: %ld KiB of memory gone\n", lost);
    check("all memory comes back", lost < LEAK_LIMIT_KB);
    full_pipe();
    one_file("/tmp/ipcstress.log");
    one_file("/ipcstress.log");
    one_file("/fat/ipcstress.log");
    busy_init(share);
    printf("ipcstress: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
