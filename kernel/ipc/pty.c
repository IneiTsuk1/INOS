#include "pty.h"
#include "heap.h"
#include "inos/errno.h"
#include "lock.h"
#include "poll.h"
#include "string.h"
#include "thread.h"

#define LINE_SIZE   1024u           /* the longest line typed at once */
#define INPUT_SIZE  4096u           /* typed, not read yet: a power of two */
#define OUTPUT_SIZE 16384u          /* to show, not read yet: a power of two */
#define END_MARK    0x100           /* in the input: Ctrl+D, a read of 0 bytes */

#define CTRL_KEY(c) ((c) & 0x1F)

struct pty {
    struct lock lock;               /* guards everything below */
    bool master_open, slave_open;
    struct termios settings;
    struct winsize size;
    int session;                    /* whose terminal it is; 0: nobody's */
    int group;                      /* in the foreground: gets SIGINT, SIGQUIT, SIGTSTP, SIGHUP, SIGWINCH */
    uint8_t line[LINE_SIZE];        /* being typed: the slave sees it after Enter */
    uint32_t line_length;
    uint16_t input[INPUT_SIZE];     /* a ring: bytes, and END_MARKs */
    uint32_t input_head, input_count;
    uint8_t output[OUTPUT_SIZE];    /* a ring */
    uint32_t output_head, output_count;
    struct wait_queue slave_readers, slave_writers, master_readers, master_writers;
};

struct pty *pty_create(void) {
    struct pty *p = kmalloc(sizeof(*p));
    if (p == NULL) return NULL;
    memset(p, 0, sizeof(*p));
    p->master_open = p->slave_open = true;
    p->settings.c_iflag = ICRNL;
    p->settings.c_oflag = OPOST | ONLCR;
    p->settings.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK;
    p->size = (struct winsize){ .ws_row = 24, .ws_col = 80 };
    return p;
}

/* Sleep on `q` with the lock held; returns with it held. False if a signal came. */
static bool wait_on(struct pty *p, struct wait_queue *q) {
    struct thread *me = thread_current();
    wait_queue_add(q, me);
    lock_release(&p->lock);
    bool ok = thread_block_interruptible();
    lock_acquire(&p->lock);
    wait_queue_remove(q, me);
    return ok;
}

/* ---- The two rings (with the lock held) --------------------------------------- */

static bool put_input(struct pty *p, uint16_t c) {
    if (p->input_count == INPUT_SIZE) return false;
    p->input[(p->input_head + p->input_count++) & (INPUT_SIZE - 1)] = c;
    return true;
}

static void put_output(struct pty *p, uint8_t c) {
    p->output[(p->output_head + p->output_count++) & (OUTPUT_SIZE - 1)] = c;
}

/* One byte from a program, or an echo. False if there is no room. */
static bool show(struct pty *p, uint8_t c) {
    bool two = c == '\n' && (p->settings.c_oflag & OPOST) && (p->settings.c_oflag & ONLCR);
    if (p->output_count + 1 + two > OUTPUT_SIZE) return false;
    if (two) put_output(p, '\r');
    put_output(p, c);
    return true;
}

/* ---- What is typed ------------------------------------------------------------- */

static bool is_control(uint8_t c) {
    return (c < ' ' && c != '\t') || c == 0x7F;
}

static void echo(struct pty *p, uint8_t c) {
    uint32_t local = p->settings.c_lflag;
    if (c == '\n' && (local & ICANON) && (local & ECHONL)) local |= ECHO;
    if (!(local & ECHO)) return;
    if (is_control(c) && c != '\n') {               /* as ^C */
        show(p, '^');
        c ^= 0x40;
    }
    show(p, c);
}

/* Take the last character off the line, and off the screen. */
static void erase(struct pty *p) {
    if (p->line_length == 0) return;
    uint8_t c = p->line[--p->line_length];
    while (p->line_length > 0 && (c & 0xC0) == 0x80) c = p->line[--p->line_length];    /* all of a UTF-8 one */
    if (!(p->settings.c_lflag & ECHO)) return;
    for (int i = 0; i < (is_control(c) ? 2 : 1); i++) {
        show(p, '\b');
        show(p, ' ');
        show(p, '\b');
    }
}

static void finish_line(struct pty *p) {
    for (uint32_t i = 0; i < p->line_length; i++) put_input(p, p->line[i]);
    p->line_length = 0;
}

/* Room for the line, and what ends it. */
static bool line_fits(const struct pty *p) {
    return INPUT_SIZE - p->input_count > p->line_length;
}

static void forget_input(struct pty *p) {
    p->line_length = p->input_count = 0;
}

/* One typed byte. False if it must wait for the slave to read. *sig is the
   signal it stands for, for the caller to send once the lock is free. */
static bool typed(struct pty *p, uint8_t c, int *sig) {
    uint32_t local = p->settings.c_lflag;
    if (c == '\r' && (p->settings.c_iflag & ICRNL)) c = '\n';
    if ((local & ISIG) && (c == CTRL_KEY('C') || c == CTRL_KEY('\\') || c == CTRL_KEY('Z'))) {
        *sig = c == CTRL_KEY('C') ? SIGINT : c == CTRL_KEY('Z') ? SIGTSTP : SIGQUIT;
        forget_input(p);
        echo(p, c);
        if (local & ECHO) show(p, '\n');
        return true;
    }
    if (!(local & ICANON)) {
        if (!put_input(p, c)) return false;
        echo(p, c);
        return true;
    }
    if (c == '\n' || c == CTRL_KEY('D')) {
        if (!line_fits(p)) return false;
        bool empty = p->line_length == 0;
        finish_line(p);
        if (c == '\n') {
            put_input(p, c);
            echo(p, c);
        } else if (empty) {
            put_input(p, END_MARK);
        }
    } else if (c == '\b' || c == 0x7F) {
        erase(p);
    } else if (c == CTRL_KEY('U')) {
        while (p->line_length > 0) erase(p);
    } else if (c == CTRL_KEY('W')) {
        while (p->line_length > 0 && p->line[p->line_length - 1] == ' ') erase(p);
        while (p->line_length > 0 && p->line[p->line_length - 1] != ' ') erase(p);
    } else if (p->line_length < LINE_SIZE) {        /* full: the key does nothing */
        p->line[p->line_length++] = c;
        echo(p, c);
    }
    return true;
}

static int64_t master_write(struct pty *p, const uint8_t *in, uint64_t length, bool nonblock) {
    uint64_t done = 0;
    int64_t error = 0;
    while (done < length && error == 0) {
        int sig = 0;
        if (!p->slave_open) {
            error = -EIO;
        } else if (typed(p, in[done], &sig)) {
            done++;
            if (sig && p->group) {
                int group = p->group;
                lock_release(&p->lock);
                thread_signal_group(group, sig);
                lock_acquire(&p->lock);
            }
        } else if (nonblock || done > 0) {
            break;
        } else {
            wait_queue_wake_all(&p->slave_readers);
            if (!wait_on(p, &p->master_writers)) error = -EINTR;
        }
    }
    if (done) {
        wait_queue_wake_all(&p->slave_readers);
        wait_queue_wake_all(&p->master_readers);    /* the echo */
    }
    return done > 0 ? (int64_t)done : error ? error : length ? -EAGAIN : 0;
}

/* ---- What the programs read and print -------------------------------------------- */

static int64_t slave_read(struct pty *p, uint8_t *out, uint64_t length, bool nonblock) {
    while (p->input_count == 0) {
        if (!p->master_open) return 0;
        if (nonblock) return -EAGAIN;
        if (!wait_on(p, &p->slave_readers)) return -EINTR;
    }
    uint64_t n = 0;
    while (n < length && p->input_count > 0) {
        uint16_t c = p->input[p->input_head];
        if (c == END_MARK && n > 0) break;          /* the next read gives the end */
        p->input_head = (p->input_head + 1) & (INPUT_SIZE - 1);
        p->input_count--;
        if (c == END_MARK) break;
        out[n++] = (uint8_t)c;
        if (c == '\n' && (p->settings.c_lflag & ICANON)) break;     /* one line at a time */
    }
    wait_queue_wake_all(&p->master_writers);
    return (int64_t)n;
}

static int64_t slave_write(struct pty *p, const uint8_t *in, uint64_t length, bool nonblock) {
    uint64_t done = 0;
    while (done < length) {
        if (!p->master_open) return done > 0 ? (int64_t)done : -EIO;
        if (show(p, in[done])) {
            done++;
            continue;
        }
        wait_queue_wake_all(&p->master_readers);
        poll_notify();                              /* the master may be waiting in poll */
        if (nonblock) return done > 0 ? (int64_t)done : -EAGAIN;
        if (!wait_on(p, &p->slave_writers)) return done > 0 ? (int64_t)done : -EINTR;
    }
    wait_queue_wake_all(&p->master_readers);
    return (int64_t)done;
}

static int64_t master_read(struct pty *p, uint8_t *out, uint64_t length, bool nonblock) {
    while (p->output_count == 0) {
        if (!p->slave_open) return 0;
        if (nonblock) return -EAGAIN;
        if (!wait_on(p, &p->master_readers)) return -EINTR;
    }
    uint64_t n = length < p->output_count ? length : p->output_count;
    uint64_t first = OUTPUT_SIZE - p->output_head < n ? OUTPUT_SIZE - p->output_head : n;
    memcpy(out, p->output + p->output_head, first);
    memcpy(out + first, p->output, n - first);
    p->output_head = (uint32_t)((p->output_head + n) & (OUTPUT_SIZE - 1));
    p->output_count -= (uint32_t)n;
    wait_queue_wake_all(&p->slave_writers);
    return (int64_t)n;
}

int64_t pty_read(struct pty *p, bool master, void *buffer, uint64_t length, bool nonblock) {
    if (length == 0) return 0;
    lock_acquire(&p->lock);
    int64_t n = master ? master_read(p, buffer, length, nonblock) : slave_read(p, buffer, length, nonblock);
    lock_release(&p->lock);
    if (n > 0) poll_notify();
    return n;
}

int64_t pty_write(struct pty *p, bool master, const void *data, uint64_t length, bool nonblock) {
    lock_acquire(&p->lock);
    int64_t n = master ? master_write(p, data, length, nonblock) : slave_write(p, data, length, nonblock);
    lock_release(&p->lock);
    if (n > 0) poll_notify();
    return n;
}

void pty_close(struct pty *p, bool master) {
    lock_acquire(&p->lock);
    if (master) p->master_open = false;
    else p->slave_open = false;
    int group = master ? p->group : 0, session = master ? p->session : 0;
    bool unused = !p->master_open && !p->slave_open;
    wait_queue_wake_all(&p->slave_readers);
    wait_queue_wake_all(&p->slave_writers);
    wait_queue_wake_all(&p->master_readers);
    wait_queue_wake_all(&p->master_writers);
    lock_release(&p->lock);
    if (unused) kfree(p);
    if (!unused && group) thread_signal_group(group, SIGHUP);
    /* The shell too, while something else is in the foreground: it tells its jobs. */
    if (!unused && session && session != group) thread_signal(session, SIGHUP);
    poll_notify();
}

int pty_poll(struct pty *p, bool master) {
    lock_acquire(&p->lock);
    int r = 0;
    if (master) {
        if (p->output_count > 0) r |= POLLIN;
        if (!p->slave_open) r |= POLLIN | POLLHUP;
        else if (line_fits(p)) r |= POLLOUT;
    } else {
        if (p->input_count > 0) r |= POLLIN;
        if (!p->master_open) r |= POLLIN | POLLHUP;
        else if (p->output_count < OUTPUT_SIZE - 1) r |= POLLOUT;
    }
    lock_release(&p->lock);
    return r;
}

/* ---- Settings --------------------------------------------------------------------- */

void pty_get_settings(struct pty *p, struct termios *out) {
    lock_acquire(&p->lock);
    *out = p->settings;
    lock_release(&p->lock);
}

void pty_set_settings(struct pty *p, const struct termios *settings, bool flush) {
    lock_acquire(&p->lock);
    if (flush) forget_input(p);
    bool was_lines = p->settings.c_lflag & ICANON;
    p->settings = *settings;
    /* Half a line typed so far: a program that reads keys gets it now. */
    if (was_lines && !(settings->c_lflag & ICANON) && line_fits(p)) {
        finish_line(p);
        wait_queue_wake_all(&p->slave_readers);
    }
    lock_release(&p->lock);
    poll_notify();
}

void pty_get_size(struct pty *p, struct winsize *out) {
    lock_acquire(&p->lock);
    *out = p->size;
    lock_release(&p->lock);
}

void pty_set_size(struct pty *p, const struct winsize *size) {
    lock_acquire(&p->lock);
    bool changed = p->size.ws_row != size->ws_row || p->size.ws_col != size->ws_col;
    p->size = *size;
    int group = changed ? p->group : 0;
    lock_release(&p->lock);
    if (group) thread_signal_group(group, SIGWINCH);
}

/* ---- Job control ------------------------------------------------------------------ */

void pty_take(struct pty *p, int sid, int group) {
    lock_acquire(&p->lock);
    p->session = sid;
    p->group = group;
    lock_release(&p->lock);
}

int pty_group(struct pty *p) {
    lock_acquire(&p->lock);
    int group = p->group;
    lock_release(&p->lock);
    return group;
}

int64_t pty_set_group(struct pty *p, int sid, int group) {
    if (!thread_group_in_session(group, sid)) return -EPERM;
    lock_acquire(&p->lock);
    bool ours = p->session == sid;
    if (ours) p->group = group;
    lock_release(&p->lock);
    return ours ? 0 : -ENOTTY;
}

int64_t pty_may_use(struct pty *p, enum pty_use use) {
    struct thread *me = thread_current(), *process = thread_process(me);
    lock_acquire(&p->lock);
    bool background = p->session == process->sid && p->group != process->group;
    if (use == PTY_WRITE && !(p->settings.c_lflag & TOSTOP)) background = false;
    lock_release(&p->lock);
    if (!background) return 0;
    int sig = use == PTY_READ ? SIGTTIN : SIGTTOU;
    /* POSIX: who does not take the signal may write and change, but not read. */
    if ((me->signal_mask & SIG_BIT(sig)) || process->signal_actions[sig].handler == SIG_IGN) {
        return use == PTY_READ ? -EIO : 0;
    }
    /* Nobody could let the group go on: an error, instead of stopping for good. */
    if (thread_group_orphaned(process->group, process->sid)) return -EIO;
    thread_signal_group(process->group, sig);
    return -EINTR;
}
