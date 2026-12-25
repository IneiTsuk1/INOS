#include "unixsock.h"
#include "heap.h"
#include "inos/errno.h"
#include "lock.h"
#include "path.h"
#include "perm.h"
#include "poll.h"
#include "string.h"
#include "thread.h"

/* What may be unread at one end before a sender waits. A send is taken whole
   as long as there is less than this, so there can be one more message
   (UNIX_MESSAGE_MAX) than it says; poll's POLLOUT is then never wrong. */
#define UNREAD_BYTES    65536
#define UNREAD_MESSAGES 256
#define BACKLOG_MAX     64

struct end {
    bool closed;
    bool reads, writes;             /* not shut down */
    struct unix_message *first, *last;      /* sent to this end, not read yet */
    uint32_t bytes;
    int messages;
    struct wait_queue readers;      /* this end waits for something to read */
    struct wait_queue writers;      /* the other end waits for room here */
    struct unix_peer who;
};

struct connection {
    struct lock lock;               /* guards both ends */
    struct end ends[2];             /* 0: who connected; 1: who accepted */
    struct connection *next;        /* waiting to be accepted; names_lock */
};

struct name {
    struct name *next;
    struct unix_socket *socket;
    uint32_t uid, gid;
    uint16_t mode;
    char path[PATH_MAX];
};

struct unix_socket {
    bool stream;
    struct connection *connection;  /* set once, with names_lock; then it stays */
    int side;                       /* which end we are; set before `connection` */
    /* The rest is a server's, under names_lock. */
    struct name *name;
    bool listening;
    int backlog, waiting;
    struct connection *first, *last;        /* not accepted yet */
    struct wait_queue accepters;
    struct unix_peer who;
};

/* Guards the names, and in each socket what the comments above say. */
static struct lock names_lock;
LOCK_STATS(unix_names, &names_lock, "unix sockets");
static struct name *names;
/* Those who wait for room in some backlog. One queue for all: the server
   they wait for may be closed, and freed, meanwhile. */
static struct wait_queue connecters;

static struct connection *connection_of(struct unix_socket *s) {
    return __atomic_load_n(&s->connection, __ATOMIC_ACQUIRE);
}

static struct connection *new_connection(const struct unix_peer *a, const struct unix_peer *b) {
    struct connection *c = kmalloc(sizeof(*c));
    if (c == NULL) return NULL;
    memset(c, 0, sizeof(*c));
    c->ends[0].who = *a;
    c->ends[1].who = *b;
    for (int i = 0; i < 2; i++) c->ends[i].reads = c->ends[i].writes = true;
    return c;
}

static struct unix_socket *new_socket(bool stream, struct connection *c, int side) {
    struct unix_socket *s = kmalloc(sizeof(*s));
    if (s == NULL) return NULL;
    memset(s, 0, sizeof(*s));
    s->stream = stream;
    s->connection = c;
    s->side = side;
    return s;
}

int64_t unix_create(int type, struct unix_socket **out) {
    if (type != SOCK_STREAM && type != SOCK_SEQPACKET) return -EPROTONOSUPPORT;
    *out = new_socket(type == SOCK_STREAM, NULL, 0);
    return *out ? 0 : -ENOMEM;
}

int64_t unix_pair(int type, const struct unix_peer *me, struct unix_socket *out[2]) {
    if (type != SOCK_STREAM && type != SOCK_SEQPACKET && type != SOCK_DGRAM) return -EPROTONOSUPPORT;
    struct connection *c = new_connection(me, me);
    for (int i = 0; i < 2; i++) out[i] = c ? new_socket(type == SOCK_STREAM, c, i) : NULL;
    if (out[0] && out[1]) return 0;
    kfree(out[0]);
    kfree(out[1]);
    kfree(c);
    return -ENOMEM;
}

bool unix_is_stream(const struct unix_socket *s) {
    return s->stream;
}

/* ---- Names ----------------------------------------------------------------- */

/* With names_lock held. */
static struct name *find_name(const char *path) {
    struct name *n = names;
    while (n && strcmp(n->path, path) != 0) n = n->next;
    return n;
}

int64_t unix_bind(struct unix_socket *s, const char *path, uint32_t uid, uint32_t gid, uint16_t mode) {
    struct name *n = kmalloc(sizeof(*n));
    if (n == NULL) return -ENOMEM;
    memset(n, 0, sizeof(*n));
    memcpy(n->path, path, strlen(path) + 1);
    n->socket = s;
    n->uid = uid;
    n->gid = gid;
    n->mode = mode;
    lock_acquire(&names_lock);
    int64_t result = s->name || s->connection ? -EINVAL : find_name(path) ? -EADDRINUSE : 0;
    if (result == 0) {
        n->next = names;
        names = n;
        s->name = n;
    }
    lock_release(&names_lock);
    if (result) kfree(n);
    return result;
}

int64_t unix_listen(struct unix_socket *s, int backlog, const struct unix_peer *me) {
    lock_acquire(&names_lock);
    int64_t result = s->name == NULL || s->connection ? -EINVAL : 0;
    if (result == 0) {
        s->listening = true;
        s->backlog = backlog < 1 ? 1 : backlog > BACKLOG_MAX ? BACKLOG_MAX : backlog;
        s->who = *me;
        wait_queue_wake_all(&connecters);       /* the backlog may be longer now */
    }
    lock_release(&names_lock);
    return result;
}

int64_t unix_connect(struct unix_socket *s, const char *path, const struct unix_peer *me, bool nonblock) {
    struct connection *c = new_connection(me, me);      /* the other end is filled in below */
    if (c == NULL) return -ENOMEM;
    int64_t result = 0;
    bool done = false;
    lock_acquire(&names_lock);
    while (!done && result == 0) {
        /* From the start after each sleep: anything may have changed. */
        struct name *n = find_name(path);
        struct unix_socket *server = n ? n->socket : NULL;
        if (s->connection) result = -EISCONN;
        else if (s->listening) result = -EINVAL;
        else if (n == NULL) result = -ENOENT;
        else if (!perm_may_ids(n->uid, n->gid, n->mode, PERM_WRITE)) result = -EACCES;
        else if (server->stream != s->stream) result = -EPROTOTYPE;
        else if (!server->listening) result = -ECONNREFUSED;
        else if (server->waiting >= server->backlog) {
            if (nonblock) result = -EAGAIN;
            else if (!wait_queue_sleep(&connecters, &names_lock)) result = -EINTR;
        } else {
            c->ends[1].who = server->who;
            if (server->last) server->last->next = c;
            else server->first = c;
            server->last = c;
            server->waiting++;
            s->side = 0;
            __atomic_store_n(&s->connection, c, __ATOMIC_RELEASE);
            wait_queue_wake_all(&server->accepters);
            done = true;
        }
    }
    lock_release(&names_lock);
    if (done) poll_notify();
    else kfree(c);
    return result;
}

int64_t unix_accept(struct unix_socket *s, bool nonblock, struct unix_socket **out) {
    struct unix_socket *mine = new_socket(s->stream, NULL, 1);
    if (mine == NULL) return -ENOMEM;
    int64_t result = 0;
    lock_acquire(&names_lock);
    if (!s->listening) result = -EINVAL;
    while (s->first == NULL && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_queue_sleep(&s->accepters, &names_lock)) result = -EINTR;
    }
    if (result == 0) {
        struct connection *c = s->first;
        s->first = c->next;
        if (s->first == NULL) s->last = NULL;
        c->next = NULL;
        s->waiting--;
        mine->connection = c;
        wait_queue_wake_all(&connecters);
    }
    lock_release(&names_lock);
    if (result) kfree(mine);
    else *out = mine;
    return result;
}

/* ---- Sending and receiving --------------------------------------------------- */

static bool has_room(const struct end *to) {
    return to->bytes < UNREAD_BYTES && to->messages < UNREAD_MESSAGES;
}

/* Will what we send never be read? */
static bool broken(const struct connection *c, int side) {
    return c->ends[!side].closed || !c->ends[!side].reads || !c->ends[side].writes;
}

/* Will nothing more come to us, after what is there? */
static bool ended(const struct connection *c, int side) {
    return c->ends[!side].closed || !c->ends[!side].writes || !c->ends[side].reads;
}

int64_t unix_send(struct unix_socket *s, struct unix_message *m, bool nonblock) {
    struct connection *c = connection_of(s);
    if (c == NULL) return -ENOTCONN;
    struct end *to = &c->ends[!s->side];
    int64_t result = 0;
    bool nothing = s->stream && m->length == 0;     /* no bytes: only a message can be empty */
    lock_acquire(&c->lock);
    while (!broken(c, s->side) && !has_room(to) && !nothing && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_queue_sleep(&to->writers, &c->lock)) result = -EINTR;
    }
    if (broken(c, s->side)) result = -EPIPE;
    if (result == 0 && !nothing) {
        m->next = NULL;
        if (to->last) to->last->next = m;
        else to->first = m;
        to->last = m;
        to->bytes += m->length;
        to->messages++;
        wait_queue_wake_all(&to->readers);
    }
    lock_release(&c->lock);
    if (result == 0 && nothing) kfree(m);
    else if (result == 0) poll_notify();
    return result;
}

/* With the lock held: take the first message out of the queue. */
static struct unix_message *take_first(struct end *me) {
    struct unix_message *m = me->first;
    me->first = m->next;
    if (me->first == NULL) me->last = NULL;
    me->messages--;
    me->bytes -= m->length - m->taken;
    return m;
}

int64_t unix_receive(struct unix_socket *s, void *buffer, uint32_t size, bool peek, bool nonblock,
                     void **file) {
    struct connection *c = connection_of(s);
    if (c == NULL) return -ENOTCONN;
    struct end *me = &c->ends[s->side];
    struct unix_message *used = NULL;               /* read to their end: freed below */
    uint8_t *out = buffer;
    uint32_t n = 0;
    int64_t result = 0;
    *file = NULL;
    if (s->stream && size == 0) return 0;
    lock_acquire(&c->lock);
    while (me->first == NULL && !ended(c, s->side) && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_queue_sleep(&me->readers, &c->lock)) result = -EINTR;
    }
    struct unix_message *m = result == 0 ? me->first : NULL;
    while (m) {
        struct unix_message *next = m->next;
        if (n > 0 && m->file) break;                /* the next read's first bytes */
        uint32_t left = m->length - m->taken, part = left < size - n ? left : size - n;
        memcpy(out + n, m->data + m->taken, part);
        n += part;
        if (!peek) {
            if (m->file) {
                *file = m->file;
                m->file = NULL;
            }
            if (!s->stream || part == left) {
                take_first(me);
                m->next = used;
                used = m;
            } else {
                m->taken += part;
                me->bytes -= part;
            }
        }
        m = s->stream && n < size ? next : NULL;
    }
    if (used || (n > 0 && !peek)) wait_queue_wake_all(&me->writers);
    lock_release(&c->lock);
    if (used || (n > 0 && !peek)) poll_notify();    /* there may be room to send again */
    while (used) {
        struct unix_message *next = used->next;
        kfree(used);
        used = next;
    }
    return result ? result : n;
}

int64_t unix_shutdown(struct unix_socket *s, bool reading, bool writing) {
    struct connection *c = connection_of(s);
    if (c == NULL) return -ENOTCONN;
    struct end *me = &c->ends[s->side], *other = &c->ends[!s->side];
    lock_acquire(&c->lock);
    if (reading) me->reads = false;
    if (writing) me->writes = false;
    for (int i = 0; i < 2; i++) {                   /* whoever waits looks again */
        wait_queue_wake_all(i ? &me->readers : &other->readers);
        wait_queue_wake_all(i ? &me->writers : &other->writers);
    }
    lock_release(&c->lock);
    poll_notify();
    return 0;
}

int64_t unix_get_peer(struct unix_socket *s, struct unix_peer *out) {
    struct connection *c = connection_of(s);
    if (c == NULL) return -ENOTCONN;
    *out = c->ends[!s->side].who;                   /* written before anyone has the connection */
    return 0;
}

/* ---- Closing ------------------------------------------------------------------ */

/* One end goes; with the second the connection does. */
static void close_end(struct connection *c, int side, unix_drop_file drop) {
    struct end *me = &c->ends[side], *other = &c->ends[!side];
    lock_acquire(&c->lock);
    me->closed = true;
    struct unix_message *m = me->first;             /* no more can come: it is closed */
    me->first = me->last = NULL;
    wait_queue_wake_all(&me->writers);              /* they get -EPIPE */
    wait_queue_wake_all(&other->readers);           /* and they the end */
    bool unused = other->closed;
    lock_release(&c->lock);
    while (m) {
        struct unix_message *next = m->next;
        if (m->file) drop(m->file);
        kfree(m);
        m = next;
    }
    if (unused) kfree(c);
}

void unix_close(struct unix_socket *s, unix_drop_file drop) {
    lock_acquire(&names_lock);
    struct name *name = s->name;
    if (name) {
        struct name **link = &names;
        while (*link != name) link = &(*link)->next;
        *link = name->next;
        wait_queue_wake_all(&connecters);           /* they find that it is gone */
    }
    struct connection *waiting = s->first;
    lock_release(&names_lock);
    while (waiting) {                               /* nobody will accept these now */
        struct connection *next = waiting->next;
        close_end(waiting, 1, drop);
        waiting = next;
    }
    if (s->connection) close_end(s->connection, s->side, drop);
    kfree(name);
    kfree(s);
    poll_notify();
}

/* ---- poll ------------------------------------------------------------------- */

int unix_poll(struct unix_socket *s) {
    struct connection *c = connection_of(s);
    int r = 0;
    if (c == NULL) {
        lock_acquire(&names_lock);
        if (s->first) r = POLLIN;
        lock_release(&names_lock);
        return r;
    }
    lock_acquire(&c->lock);
    if (c->ends[s->side].first || ended(c, s->side)) r |= POLLIN;
    if (broken(c, s->side) || has_room(&c->ends[!s->side])) r |= POLLOUT;   /* a write does not wait */
    if (c->ends[!s->side].closed) r |= POLLHUP;
    lock_release(&c->lock);
    return r;
}
