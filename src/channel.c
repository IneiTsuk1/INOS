#include "channel.h"
#include "heap.h"
#include "inos/errno.h"
#include "lock.h"
#include "path.h"
#include "poll.h"
#include "string.h"
#include "thread.h"

#define MAX_UNREAD  64              /* messages waiting on one side */
#define MAX_WAITING 16              /* channels waiting to be accepted */

struct side {
    bool open;
    struct channel_message *first, *last;   /* sent to this side, not read yet */
    int unread;
    struct wait_queue readers;      /* this side waits for a message */
    struct wait_queue writers;      /* the other side waits for room here */
    struct channel_peer who;
};

struct channel {
    struct lock lock;               /* guards both sides */
    struct side sides[2];
    char app[PATH_MAX];             /* the folder of the app that connected, or "" */
    struct channel *next;           /* in a listener's queue; listeners_lock */
};

struct listener {
    char name[CHANNEL_NAME_MAX];
    struct channel_peer who;
    struct channel *first, *last;   /* connected, not accepted yet */
    int waiting;
    struct wait_queue accepters;
    struct listener *next;
};

/* Guards the list, and everything in each listener. */
static struct lock listeners_lock;
LOCK_STATS(listeners, &listeners_lock, "channel names");
static struct listener *listeners;

static bool valid_name(const char *name) {
    size_t length = strlen(name);
    if (name[0] != '/' || length < 2 || length >= CHANNEL_NAME_MAX) return false;
    for (size_t i = 1; i < length; i++) if (name[i] == '/') return false;
    return true;
}

/* With listeners_lock held. */
static struct listener *find_listener(const char *name) {
    struct listener *l = listeners;
    while (l && strcmp(l->name, name) != 0) l = l->next;
    return l;
}

/* Sleep on `q` with `lock` held; returns with it held. False if a signal came. */
static bool wait_on(struct lock *lock, struct wait_queue *q) {
    struct thread *me = thread_current();
    wait_queue_add(q, me);
    lock_release(lock);
    bool ok = thread_block_interruptible();
    lock_acquire(lock);
    wait_queue_remove(q, me);
    return ok;
}

/* ---- Names ----------------------------------------------------------------- */

int64_t channel_listen(const char *name, const struct channel_peer *me, struct listener **out) {
    if (!valid_name(name)) return -EINVAL;
    struct listener *l = kmalloc(sizeof(*l));
    if (l == NULL) return -ENOMEM;
    memset(l, 0, sizeof(*l));
    memcpy(l->name, name, strlen(name) + 1);
    l->who = *me;
    lock_acquire(&listeners_lock);
    bool taken = find_listener(name) != NULL;
    if (!taken) {
        l->next = listeners;
        listeners = l;
    }
    lock_release(&listeners_lock);
    if (taken) {
        kfree(l);
        return -EADDRINUSE;
    }
    *out = l;
    return 0;
}

int64_t channel_connect(const char *name, const struct channel_peer *me, const char *app, struct channel **out) {
    if (!valid_name(name)) return -EINVAL;
    struct channel *c = kmalloc(sizeof(*c));
    if (c == NULL) return -ENOMEM;
    memset(c, 0, sizeof(*c));
    c->sides[0].open = c->sides[1].open = true;
    c->sides[0].who = *me;
    memcpy(c->app, app, strlen(app) + 1);
    int64_t result = 0;
    lock_acquire(&listeners_lock);
    struct listener *l = find_listener(name);
    if (l == NULL) {
        result = -ECONNREFUSED;
    } else if (l->waiting == MAX_WAITING) {
        result = -EAGAIN;
    } else {
        c->sides[1].who = l->who;
        if (l->last) l->last->next = c;
        else l->first = c;
        l->last = c;
        l->waiting++;
        wait_queue_wake_all(&l->accepters);
    }
    lock_release(&listeners_lock);
    if (result) {
        kfree(c);
        return result;
    }
    poll_notify();
    *out = c;
    return 0;
}

bool channel_listening(const char *name) {
    lock_acquire(&listeners_lock);
    bool found = find_listener(name) != NULL;
    lock_release(&listeners_lock);
    return found;
}

int64_t channel_accept(struct listener *l, bool nonblock, struct channel **out) {
    int64_t result = 0;
    lock_acquire(&listeners_lock);
    while (l->first == NULL && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_on(&listeners_lock, &l->accepters)) result = -EINTR;
    }
    if (result == 0) {
        struct channel *c = l->first;
        l->first = c->next;
        if (l->first == NULL) l->last = NULL;
        c->next = NULL;
        l->waiting--;
        *out = c;
    }
    lock_release(&listeners_lock);
    return result;
}

void channel_stop_listening(struct listener *l, channel_drop_file drop) {
    lock_acquire(&listeners_lock);
    struct listener **link = &listeners;
    while (*link != l) link = &(*link)->next;
    *link = l->next;
    struct channel *c = l->first;
    lock_release(&listeners_lock);
    while (c) {                             /* nobody will accept these now */
        struct channel *next = c->next;
        channel_close(c, 1, drop);
        c = next;
    }
    kfree(l);
}

/* ---- Messages --------------------------------------------------------------- */

int64_t channel_send(struct channel *c, int side, struct channel_message *m, bool nonblock) {
    struct side *to = &c->sides[!side];
    int64_t result = 0;
    lock_acquire(&c->lock);
    while (to->open && to->unread == MAX_UNREAD && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_on(&c->lock, &to->writers)) result = -EINTR;
    }
    if (!to->open) result = -EPIPE;
    if (result == 0) {
        m->next = NULL;
        if (to->last) to->last->next = m;
        else to->first = m;
        to->last = m;
        to->unread++;
        wait_queue_wake_all(&to->readers);
    }
    lock_release(&c->lock);
    if (result == 0) poll_notify();
    return result;
}

int64_t channel_receive(struct channel *c, int side, uint32_t size, bool nonblock,
                        struct channel_message **out) {
    struct side *me = &c->sides[side];
    int64_t result = 0;
    *out = NULL;
    lock_acquire(&c->lock);
    while (me->first == NULL && c->sides[!side].open && result == 0) {
        if (nonblock) result = -EAGAIN;
        else if (!wait_on(&c->lock, &me->readers)) result = -EINTR;
    }
    struct channel_message *m = me->first;
    if (result == 0 && m && m->length > size) result = -EMSGSIZE;
    if (result == 0 && m) {
        me->first = m->next;
        if (me->first == NULL) me->last = NULL;
        me->unread--;
        wait_queue_wake_all(&me->writers);
        *out = m;
    }
    lock_release(&c->lock);
    if (*out) poll_notify();                /* there is room to send again */
    return result;
}

void channel_get_peer(struct channel *c, int side, struct channel_peer *out) {
    *out = c->sides[!side].who;             /* written once, before anyone has the channel */
}

const char *channel_app(const struct channel *c) {
    return c->app;                          /* written once, too */
}

void channel_close(struct channel *c, int side, channel_drop_file drop) {
    struct side *me = &c->sides[side];
    lock_acquire(&c->lock);
    me->open = false;
    struct channel_message *m = me->first;  /* no more can come: it is closed */
    me->first = me->last = NULL;
    me->unread = 0;
    wait_queue_wake_all(&me->writers);      /* they get -EPIPE */
    wait_queue_wake_all(&c->sides[!side].readers);      /* and they the end */
    bool unused = !c->sides[!side].open;
    lock_release(&c->lock);
    while (m) {
        struct channel_message *next = m->next;
        if (m->file) drop(m->file);
        kfree(m);
        m = next;
    }
    poll_notify();
    if (unused) kfree(c);
}

/* ---- poll ------------------------------------------------------------------- */

int channel_poll(struct channel *c, int side) {
    lock_acquire(&c->lock);
    struct side *me = &c->sides[side], *other = &c->sides[!side];
    int r = me->first ? POLLIN : 0;
    if (!other->open) r |= POLLIN | POLLHUP;            /* receive does not wait: the end */
    else if (other->unread < MAX_UNREAD) r |= POLLOUT;
    lock_release(&c->lock);
    return r;
}

int channel_listener_poll(struct listener *l) {
    lock_acquire(&listeners_lock);
    int r = l->first ? POLLIN : 0;
    lock_release(&listeners_lock);
    return r;
}
