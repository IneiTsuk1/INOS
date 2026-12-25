/* ipctest: calls that start again after a signal (SA_RESTART), eventfd,
   semaphores (between threads and between programs) and Unix sockets.
   Prints what it checks; exits with the number of failures. */
#include "libc.h"

#define SOCKET_PATH "/tmp/ipctest.socket"

static int failures;

static void check(bool ok, const char *what) {
    printf("  %-58s %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static bool failed_with(long result, int error) {
    return result < 0 && errno == error;
}

static bool ended_well(pid_t pid) {
    int status = -1;
    return waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int poll_one(int fd, int events, int ms) {
    struct pollfd p = { fd, (short)events, 0 };
    return poll(&p, 1, ms) == 1 ? p.revents : 0;
}

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- SA_RESTART ---- */

static volatile sig_atomic_t signals;

static void on_signal(int sig) {
    (void)sig;
    signals++;
}

static void catch(int flags) {
    struct sigaction act = { on_signal, 0, flags };
    sigaction(SIGUSR1, &act, NULL);
    signals = 0;
}

/* A child that sends us three signals, 20 ms apart, and then writes to fd. */
static pid_t pest(int fd, const void *data, size_t length) {
    pid_t pid = fork();
    if (pid != 0) return pid;
    for (int i = 0; i < 3; i++) {
        usleep(20000);
        kill(getppid(), SIGUSR1);
    }
    usleep(20000);
    _exit(write(fd, data, length) == (ssize_t)length ? 0 : 1);
}

/* The program's stack and registers must be as they were: many calls, each
   perhaps interrupted at any point. */
static void test_restart(void) {
    printf("Calls that start again after a signal:\n");
    int fds[2];
    char c = 0;
    pipe(fds);
    catch(SA_RESTART);
    pid_t pid = pest(fds[1], "x", 1);
    ssize_t n = read(fds[0], &c, 1);
    check(n == 1 && c == 'x' && signals == 3, "SA_RESTART: read goes on through 3 signals");
    ended_well(pid);

    catch(0);
    pid = pest(fds[1], "y", 1);
    n = read(fds[0], &c, 1);
    check(failed_with(n, EINTR) && signals == 1, "without it: EINTR after the first");
    while (read(fds[0], &c, 1) < 0) { }
    ended_well(pid);

    /* waitpid, through int 0x80 too: both instructions are two bytes long. */
    catch(SA_RESTART);
    pid_t child = fork();
    if (child == 0) {
        for (int i = 0; i < 3; i++) {
            usleep(20000);
            kill(getppid(), SIGUSR1);
        }
        usleep(20000);
        _exit(5);
    }
    int status = 0;
    long r;
    __asm__ volatile ("int $0x80" : "=a"(r) : "a"((long)SYS_WAITPID), "D"((long)child), "S"(&status), "d"(0L)
                      : "rcx", "r11", "memory");
    check(r == child && WEXITSTATUS(status) == 5 && signals == 3, "waitpid by int 0x80 goes on too");

    /* A futex without a limit, and a full pipe. */
    static volatile int word;
    catch(SA_RESTART);
    pid = pest(fds[1], "z", 1);
    struct timespec limit = { 5, 0 };
    r = futex(&word, FUTEX_WAIT, 0, &limit);
    check(failed_with(r, EINTR), "a futex with a time limit: EINTR all the same");
    ended_well(pid);
    read(fds[0], &c, 1);

    catch(SA_RESTART);
    pid = pest(fds[1], "p", 1);
    r = poll_one(fds[1], 0, -1);
    check(signals == 1 && r == 0, "poll: EINTR all the same, as POSIX says");
    ended_well(pid);

    /* Stopped and continued, with no handler: nobody is told. */
    int out[2];
    pipe(out);
    child = fork();
    if (child == 0) {
        read(fds[0], &c, 1);                    /* the pest's */
        n = read(fds[0], &c, 1);
        write(out[1], n == 1 ? &c : "!", 1);
        pause();
        write(out[1], "?", 1);                  /* must not get here */
        _exit(0);
    }
    usleep(30000);
    kill(child, SIGSTOP);
    waitpid(child, &status, WUNTRACED);
    kill(child, SIGCONT);
    usleep(20000);
    write(fds[1], "s", 1);
    read(out[0], &c, 1);
    check(c == 's', "read goes on after SIGSTOP and SIGCONT");
    usleep(30000);
    kill(child, SIGSTOP);
    waitpid(child, &status, WUNTRACED);
    kill(child, SIGCONT);
    check(poll_one(out[0], POLLIN, 100) == 0, "and so does pause");
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    for (int i = 0; i < 2; i++) {
        close(fds[i]);
        close(out[i]);
    }

    /* Many small reads under a rain of signals: every byte once, in order. */
    pipe(fds);
    catch(SA_RESTART);
    pid_t me = getpid(), writer = fork();
    if (writer == 0) {
        close(fds[0]);
        for (int i = 0; i < 20000; i++) {
            char b = (char)i;
            if (write(fds[1], &b, 1) != 1) _exit(1);
            if (i % 5 == 0) kill(me, SIGUSR1);
            if (i % 50 == 0) sched_yield();
        }
        _exit(0);
    }
    close(fds[1]);
    int count = 0;
    bool right = true;
    while ((n = read(fds[0], &c, 1)) == 1) right &= c == (char)count++;
    check(n == 0 && right && count == 20000, "20000 reads among thousands of signals: all right");
    ended_well(writer);
    close(fds[0]);
    signal(SIGUSR1, SIG_DFL);
}

/* ---- eventfd ---- */

static void *add_later(void *arg) {
    usleep(30000);
    eventfd_write(*(int *)arg, 5);
    return NULL;
}

static void test_eventfd(void) {
    printf("eventfd:\n");
    eventfd_t value = 0;
    int e = eventfd(3, EFD_CLOEXEC);
    check(e >= 0 && fcntl(e, F_GETFD) == FD_CLOEXEC, "eventfd makes one");
    check(eventfd_write(e, 4) == 0 && eventfd_read(e, &value) == 0 && value == 7, "3 and 4 more: a read gives 7");
    check(poll_one(e, POLLIN | POLLOUT, 0) == POLLOUT, "then it is 0: only writable");
    fcntl(e, F_SETFL, O_NONBLOCK);
    check(failed_with(eventfd_read(e, &value), EAGAIN), "a read would wait: EAGAIN with O_NONBLOCK");
    check(failed_with(read(e, &value, 4), EINVAL), "less than 8 bytes: EINVAL");
    check(failed_with(eventfd_write(e, UINT64_MAX), EINVAL), "adding the largest number: EINVAL");
    check(eventfd_write(e, UINT64_MAX - 1) == 0 && failed_with(eventfd_write(e, 1), EAGAIN) &&
          poll_one(e, POLLIN | POLLOUT, 0) == POLLIN, "full: EAGAIN, and not writable");
    eventfd_read(e, &value);
    fcntl(e, F_SETFL, 0);
    pthread_t t;
    pthread_create(&t, NULL, add_later, &e);
    long start = now_ms();
    int events = poll_one(e, POLLIN, 5000);
    check(events == POLLIN && now_ms() - start < 1000, "a thread wakes another's poll");
    pthread_join(t, NULL);
    check(eventfd_read(e, &value) == 0 && value == 5, "with what it wrote");
    pthread_create(&t, NULL, add_later, &e);
    check(eventfd_read(e, &value) == 0 && value == 5, "and a read that waits");
    pthread_join(t, NULL);
    close(e);
    e = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    bool ones = eventfd_read(e, &value) == 0 && value == 1 && eventfd_read(e, &value) == 0 && value == 1;
    check(ones && failed_with(eventfd_read(e, &value), EAGAIN), "EFD_SEMAPHORE: 2 is 1 and 1");
    close(e);
}

/* ---- Semaphores ---- */

#define ITEMS 5000
static sem_t filled, empty, one;
static int ring[8], in_at, out_at;
static long taken_sum;

static void *put_items(void *arg) {
    for (int i = 1; i <= ITEMS; i++) {
        sem_wait(&empty);
        sem_wait(&one);
        ring[in_at++ % 8] = i;
        sem_post(&one);
        sem_post(&filled);
    }
    return arg;
}

static void *take_items(void *arg) {
    for (int i = 0; i < ITEMS; i++) {
        sem_wait(&filled);
        sem_wait(&one);
        taken_sum += ring[out_at++ % 8];
        sem_post(&one);
        sem_post(&empty);
    }
    return arg;
}

static void test_semaphores(void) {
    printf("Semaphores:\n");
    sem_t s;
    int value = -1;
    sem_init(&s, 0, 2);
    check(sem_wait(&s) == 0 && sem_trywait(&s) == 0 && failed_with(sem_trywait(&s), EAGAIN), "two to take, then EAGAIN");
    check(sem_post(&s) == 0 && sem_getvalue(&s, &value) == 0 && value == 1, "sem_post gives one back");
    sem_wait(&s);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 50000000;
    if (until.tv_nsec >= 1000000000) {
        until.tv_nsec -= 1000000000;
        until.tv_sec++;
    }
    long start = now_ms();
    int r = sem_timedwait(&s, &until), error = errno;
    long took = now_ms() - start;
    check(r < 0 && error == ETIMEDOUT && took >= 45 && took < 1000, "sem_timedwait: ETIMEDOUT after its time");
    sem_init(&s, 0, SEM_VALUE_MAX);
    check(failed_with(sem_post(&s), EOVERFLOW), "one too many: EOVERFLOW");

    sem_init(&filled, 0, 0);
    sem_init(&empty, 0, 8);
    sem_init(&one, 0, 1);
    pthread_t t[4];
    for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, i % 2 ? put_items : take_items, NULL);
    for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
    check(taken_sum == 2l * ITEMS * (ITEMS + 1) / 2, "4 threads pass 10000 numbers through a ring of 8");

    /* Between programs: the same page, once inherited, once by name. */
    sem_t *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    sem_init(&shared[0], 1, 0);
    sem_init(&shared[1], 1, 0);
    pid_t pid = fork();
    if (pid == 0) {
        for (int i = 0; i < 2000; i++) {
            sem_wait(&shared[0]);
            sem_post(&shared[1]);
        }
        _exit(0);
    }
    bool ok = true;
    for (int i = 0; i < 2000; i++) {
        sem_post(&shared[0]);
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 5;
        if (sem_timedwait(&shared[1], &until) != 0) {
            ok = false;
            kill(pid, SIGKILL);
            break;
        }
    }
    check(ended_well(pid) && ok, "two programs take turns 2000 times (shared memory)");
    munmap(shared, 4096);

    sem_unlink("/ipctest");
    check(sem_open("/ipctest", 0) == SEM_FAILED && errno == ENOENT, "sem_open of no such name: ENOENT");
    check(sem_open("ipctest", O_CREAT, 0600, 0) == SEM_FAILED && errno == EINVAL, "a name without /: EINVAL");
    sem_t *named = sem_open("/ipctest", O_CREAT | O_EXCL, 0600, 0);
    check(named != SEM_FAILED && sem_open("/ipctest", 0) == named, "sem_open makes it; again: the same one");
    int child = spawn_simple("ipctest", "post");
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 5;
    int code = -1;
    check(sem_timedwait(named, &until) == 0 && wait_code(child, &code) == child && code == 0,
          "another program posts to it by name");
    check(sem_unlink("/ipctest") == 0 && sem_open("/ipctest", 0) == SEM_FAILED, "sem_unlink takes the name away");
    check(sem_post(named) == 0 && sem_trywait(named) == 0, "it still works for who has it");
    check(sem_close(named) == 0 && sem_close(named) == 0 && failed_with(sem_close(named), EINVAL), "closed as often as opened");
}

/* ---- Unix sockets ---- */

static void test_pairs(void) {
    printf("socketpair:\n");
    int s[2], fd = -1;
    char buffer[256];
    struct stat st;
    check(failed_with(socketpair(2, SOCK_STREAM, 0, s), EOPNOTSUPP) &&
          failed_with(socketpair(AF_UNIX, 9, 0, s), EPROTONOSUPPORT), "not a domain, not a type: refused");
    check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s) == 0 && fcntl(s[1], F_GETFD) == FD_CLOEXEC &&
          fstat(s[0], &st) == 0 && S_ISSOCK(st.st_mode), "a pair of streams");
    check(write(s[0], "there", 5) == 5 && write(s[1], "back", 4) == 4 && read(s[1], buffer, 256) == 5 &&
          memcmp(buffer, "there", 5) == 0 && read(s[0], buffer, 256) == 4 && memcmp(buffer, "back", 4) == 0,
          "bytes go both ways");
    write(s[0], "abc", 3);
    write(s[0], "def", 3);
    check(unix_receive(s[1], buffer, 4, MSG_PEEK, NULL) == 4 && read(s[1], buffer, 4) == 4 &&
          memcmp(buffer, "abcd", 4) == 0 && read(s[1], buffer, 256) == 2 && memcmp(buffer, "ef", 2) == 0,
          "a stream has no borders; MSG_PEEK leaves it");
    check(failed_with(unix_receive(s[1], buffer, 4, MSG_DONTWAIT, NULL), EAGAIN), "nothing there: EAGAIN with MSG_DONTWAIT");
    check(poll_one(s[1], POLLIN | POLLOUT, 0) == POLLOUT, "poll: only writable");

    /* An open file goes along, with the first byte of its send. */
    int p[2];
    pipe(p);
    write(s[0], "12", 2);
    check(unix_send(s[0], "34", 2, 0, p[1]) == 2 && close(p[1]) == 0 &&
          unix_receive(s[1], buffer, 256, 0, &fd) == 2 && fd == -1 &&
          unix_receive(s[1], buffer, 256, 0, &fd) == 2 && fd >= 0 && write(fd, "through", 7) == 7 &&
          read(p[0], buffer, 256) == 7, "a pipe goes along, in its place");
    close(fd);
    check(read(p[0], buffer, 1) == 0, "and is closed with the last of them");
    pipe(p);
    unix_send(s[0], "x", 1, 0, p[1]);
    close(p[1]);
    check(read(s[1], buffer, 1) == 1 && read(p[0], buffer, 1) == 0, "read drops a file that came along");
    close(p[0]);
    check(failed_with(unix_send(s[0], "x", 1, 0, s[1]), EINVAL), "a socket cannot go: EINVAL");

    /* Full, then the end. */
    static char block[4096];
    fcntl(s[0], F_SETFL, O_NONBLOCK);
    long sent = 0, got = 0;
    ssize_t n;
    while ((n = write(s[0], block, sizeof(block))) > 0) sent += n;
    check(n < 0 && errno == EAGAIN && sent >= 65536 && poll_one(s[0], POLLOUT, 0) == 0, "full: EAGAIN, and not writable");
    unix_shutdown(s[0], SHUT_WR);
    while ((n = read(s[1], block, sizeof(block))) > 0) got += n;
    check(n == 0 && got == sent, "SHUT_WR: the rest is read, then 0");
    check(write(s[1], "still", 5) == 5 && read(s[0], buffer, 256) == 5, "the other way still works");
    check(failed_with(unix_send(s[0], "x", 1, MSG_NOSIGNAL, -1), EPIPE), "writing after it: EPIPE");
    close(s[1]);
    check((poll_one(s[0], POLLIN, 0) & (POLLIN | POLLHUP)) == (POLLIN | POLLHUP) && read(s[0], buffer, 1) == 0,
          "closed: POLLHUP, and read gives 0");
    signal(SIGPIPE, on_signal);
    signals = 0;
    check(failed_with(write(s[0], "x", 1), EPIPE) && signals == 1, "a write: SIGPIPE and EPIPE");
    signal(SIGPIPE, SIG_DFL);
    close(s[0]);

    /* Messages. */
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, s);
    write(s[0], "one", 3);
    write(s[0], "", 0);
    write(s[0], "three", 5);
    check(read(s[1], buffer, 256) == 3 && read(s[1], buffer, 256) == 0 && read(s[1], buffer, 2) == 2 &&
          failed_with(unix_receive(s[1], buffer, 256, MSG_DONTWAIT, NULL), EAGAIN),
          "SOCK_SEQPACKET: whole messages, or what fits");
    static char big[UNIX_MESSAGE_MAX + 1];
    check(failed_with(write(s[0], big, sizeof(big)), EMSGSIZE) && write(s[0], big, UNIX_MESSAGE_MAX) == UNIX_MESSAGE_MAX &&
          read(s[1], big, sizeof(big)) == UNIX_MESSAGE_MAX, "up to 64 KiB each");
    close(s[0]);
    close(s[1]);
}

/* A client: numbers there, and each comes back one larger. */
static int client(int number) {
    int s = unix_socket(SOCK_STREAM);
    if (s < 0 || unix_connect(s, SOCKET_PATH) != 0) return 1;
    for (int i = 0; i < 300; i++) {
        int out = number * 1000 + i, in = 0;
        if (write(s, &out, sizeof(out)) != sizeof(out)) return 2;
        for (size_t have = 0; have < sizeof(in);) {
            ssize_t n = read(s, (char *)&in + have, sizeof(in) - have);
            if (n <= 0) return 3;
            have += (size_t)n;
        }
        if (in != out + 1) return 4;
    }
    return 0;
}

/* One end fills, the other checks: more than fits at once, in odd sizes. */
static bool large_transfer(void) {
    enum { TOTAL = 2000000 };
    int s[2];
    static unsigned char data[8000];
    socketpair(AF_UNIX, SOCK_STREAM, 0, s);
    pid_t pid = fork();
    if (pid == 0) {
        close(s[1]);
        for (int at = 0; at < TOTAL;) {
            int n = 1 + at % 7919;
            if (n > TOTAL - at) n = TOTAL - at;
            for (int i = 0; i < n; i++) data[i] = (unsigned char)((at + i) * 31 >> 3);
            if (write(s[0], data, (size_t)n) != n) _exit(1);
            at += n;
        }
        _exit(0);
    }
    close(s[0]);
    int at = 0;
    ssize_t n;
    bool right = true;
    while ((n = read(s[1], data, 1 + (size_t)at % 5000)) > 0) {
        for (ssize_t i = 0; i < n; i++) right &= data[i] == (unsigned char)((at + i) * 31 >> 3);
        at += (int)n;
    }
    close(s[1]);
    return ended_well(pid) && right && at == TOTAL;
}

static void test_names(void) {
    printf("Unix sockets with names:\n");
    int server = unix_socket(SOCK_STREAM | SOCK_CLOEXEC), other = unix_socket(SOCK_STREAM);
    char c;
    check(failed_with(unix_connect(other, SOCKET_PATH), ENOENT), "connect to no such name: ENOENT");
    check(failed_with(unix_listen(server, 4), EINVAL) && failed_with(write(server, "x", 1), ENOTCONN) &&
          failed_with(read(server, &c, 1), ENOTCONN), "without a name or a connection: EINVAL, ENOTCONN");
    check(failed_with(unix_bind(server, "/no/such/place"), ENOENT) && failed_with(unix_bind(server, "/tmp"), EADDRINUSE),
          "bind where nothing can be, or something is: refused");
    check(unix_bind(server, SOCKET_PATH) == 0 && failed_with(unix_bind(other, SOCKET_PATH), EADDRINUSE),
          "bind gives it a name, once");
    check(failed_with(unix_connect(other, SOCKET_PATH), ECONNREFUSED), "nobody listens yet: ECONNREFUSED");
    check(unix_listen(server, 2) == 0 && poll_one(server, POLLIN, 0) == 0, "listen");
    int packets = unix_socket(SOCK_SEQPACKET);
    check(failed_with(unix_connect(packets, SOCKET_PATH), EPROTOTYPE), "a socket of another type: EPROTOTYPE");
    close(packets);

    check(unix_connect(other, SOCKET_PATH) == 0 && poll_one(server, POLLIN, 0) == POLLIN, "connect, and poll sees it");
    check(failed_with(unix_connect(other, SOCKET_PATH), EISCONN), "twice: EISCONN");
    check(write(other, "early", 5) == 5, "it can be written to at once");
    int third = unix_socket(SOCK_STREAM | SOCK_NONBLOCK), fourth = unix_socket(SOCK_STREAM | SOCK_NONBLOCK);
    check(unix_connect(third, SOCKET_PATH) == 0 && failed_with(unix_connect(fourth, SOCKET_PATH), EAGAIN),
          "the backlog is full: EAGAIN with SOCK_NONBLOCK");
    char buffer[16];
    int a = unix_accept(server, SOCK_CLOEXEC);
    check(a >= 0 && fcntl(a, F_GETFD) == FD_CLOEXEC && read(a, buffer, 16) == 5, "accept, and read what was sent");
    struct unix_peer peer;
    check(unix_peer(a, &peer) == 0 && peer.pid == getpid() && peer.uid == geteuid(), "unix_peer says who it is");
    close(a);
    close(other);
    close(fourth);

    /* A client that nobody accepts sees the end when the server goes. */
    fcntl(third, F_SETFL, 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(server);
        _exit(read(third, buffer, 1) == 0 ? 0 : 1);
    }
    usleep(20000);
    close(server);
    check(ended_well(pid), "the server goes: who waits reads 0");
    close(third);
    server = unix_socket(SOCK_STREAM);
    check(unix_bind(server, SOCKET_PATH) == 0, "and the name is free again");

    /* Another user needs write permission. */
    unix_listen(server, 2);
    pid = fork();
    if (pid == 0) {
        if (setgid(65534) != 0 || setuid(65534) != 0) _exit(2);
        int s = unix_socket(SOCK_STREAM);
        _exit(failed_with(unix_connect(s, SOCKET_PATH), EACCES) && failed_with(unix_bind(s, "/etc/x"), EACCES) ? 0 : 1);
    }
    check(ended_well(pid), "another user may not connect (umask 022), or bind in /etc");

    /* Eight clients, one server with poll; more than its backlog at once. */
    pid_t clients[8];
    for (int i = 0; i < 8; i++) {
        clients[i] = fork();
        if (clients[i] == 0) {
            close(server);
            _exit(client(i));
        }
    }
    struct pollfd fds[9] = { { server, POLLIN, 0 } };
    int open_now = 0, seen = 0;
    bool ok = true;
    for (int i = 1; i < 9; i++) fds[i].fd = -1;
    while ((seen < 8 || open_now > 0) && ok) {
        if (poll(fds, 9, 5000) <= 0) ok = false;
        for (int i = 1; i < 9 && ok; i++) {
            if (fds[i].fd < 0 || !fds[i].revents) continue;
            int number;
            ssize_t n = read(fds[i].fd, &number, sizeof(number));
            number++;
            if (n == sizeof(number)) {
                ok = write(fds[i].fd, &number, sizeof(number)) == sizeof(number);
            } else {
                ok = n == 0;
                close(fds[i].fd);
                fds[i].fd = -1;
                open_now--;
            }
        }
        if (ok && (fds[0].revents & POLLIN)) {
            int i = 1;
            while (fds[i].fd >= 0) i++;
            fds[i] = (struct pollfd){ unix_accept(server, 0), POLLIN, 0 };
            ok = fds[i].fd >= 0;
            open_now++;
            seen++;
        }
    }
    for (int i = 0; i < 8; i++) {
        if (!ok) kill(clients[i], SIGKILL);
        ok = ended_well(clients[i]) && ok;
    }
    check(ok, "a server with 8 clients at once: every answer is right");
    close(server);
    check(large_transfer(), "2 MB through a pair, in odd sizes: every byte right");
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "post") == 0) {
        sem_t *s = sem_open("/ipctest", 0);
        return s != SEM_FAILED && sem_post(s) == 0 ? 0 : 1;
    }
    test_restart();
    test_eventfd();
    test_semaphores();
    test_pairs();
    test_names();
    printf("ipctest: %d failure%s\n", failures, failures == 1 ? "" : "s");
    return failures;
}
