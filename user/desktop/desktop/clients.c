#include "desktop.h"
#include "apps.h"
#include "session.h"
#include "settings.h"

/* A connected program. It has a window once it has sent DISPLAY_OPEN, or one
   that is not in the pile (panels.c) after DISPLAY_PANEL. */
struct client {
    int channel;                    /* -1: a free entry */
    struct window *window;
    bool is_panel;
    bool trusted;                   /* may_manage */
    int64_t since;                  /* when it connected */
};
static struct client clients[MAX_CLIENTS];
static int listener = -1;

#define MESSAGES_A_TURN 64          /* from one program, before the others get theirs */
#define CLIENT_US 1000000           /* a new client's place is safe so long */

bool clients_start(int channel) {
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].channel = -1;
    listener = channel;
    return fcntl(listener, F_SETFL, O_NONBLOCK) == 0 && fcntl(listener, F_SETFD, FD_CLOEXEC) == 0;
}

/* ---- Events, to a program ---------------------------------------------------------- */

/* Send as many as its channel has room for. The rest wait in the window:
   we never wait for a program. */
static void send_waiting(struct window *w) {
    int sent = 0;
    while (w->opened && sent < w->event_count) {
        const struct window_event *e = &w->events[sent];
        int fd = -1;
        struct display_message m = { .type = DISPLAY_EVENT, .event = e->type, .key = e->key,
                                     .x = e->x, .y = e->y, .buttons = e->buttons,
                                     .wheel = e->wheel, .modifiers = e->modifiers, .kind = e->kind };
        if (e->type == EVENT_PASTE && has_clipboard(w)) fd = clipboard_get(&m.width, &m.key);
        if (e->type == EVENT_DRAG) m.id = drag_step();
        if (e->type == EVENT_DROP) {
            fd = w->drop_fd;
            m.width = w->drop_length;
        }
        if (channel_send(w->channel, &m, sizeof(m), fd) < 0 && errno == EAGAIN) break;
        if (e->type == EVENT_DROP) {            /* the message has it now */
            close(w->drop_fd);
            w->drop_fd = -1;
        }
        sent++;                                 /* sent, or nobody is there: clients_handle sees that */
    }
    w->event_count -= sent;
    memmove(w->events, w->events + sent, (size_t)w->event_count * sizeof(w->events[0]));
}

void send_event(struct window *w, struct window_event e) {
    struct window_event *last = w->event_count > 0 ? &w->events[w->event_count - 1] : NULL;
    /* A program that is behind needs only the newest position and size. */
    bool newer = last && last->type == e.type &&
                 ((e.type == EVENT_MOUSE && last->buttons == e.buttons) || e.type == EVENT_RESIZE ||
                  e.type == EVENT_DRAG || e.type == EVENT_THEME || e.type == PANEL_CHANGED);
    /* The last places are for what a program must not miss. */
    bool small = e.type == EVENT_KEY || e.type == EVENT_MOUSE || e.type == EVENT_WHEEL || e.type == EVENT_PASTE ||
                 e.type == EVENT_DRAG;
    if (last && last->type == EVENT_WHEEL && e.type == EVENT_WHEEL) {
        e.wheel += last->wheel;                 /* but every step of the wheel */
        newer = true;
    }
    if (newer) *last = e;
    else if (w->event_count < (small ? EVENT_QUEUE - 8 : EVENT_QUEUE)) w->events[w->event_count++] = e;
    send_waiting(w);
}

void send_close(struct window *w) {
    if (w->close_sent) return;
    w->close_sent = true;
    send_event(w, (struct window_event){ .type = EVENT_CLOSE });
}

/* ---- Frames ---- */

#define HIDDEN_FRAME_US 1000000     /* a window nobody sees gets one a second */

bool frames_wanted(void) {
    for (struct window *w = bottom; w; w = w->next) if (w->wants_frame && !hidden(w)) return true;
    return false;
}

void send_frames(int64_t now) {
    static int64_t last_hidden;
    bool all = now - last_hidden >= HIDDEN_FRAME_US;
    if (all) last_hidden = now;
    for (struct window *w = bottom; w; w = w->next) {
        if (!w->wants_frame || (hidden(w) && !all)) continue;
        w->wants_frame = false;
        send_event(w, (struct window_event){ .type = EVENT_FRAME });
    }
}

/* ---- Messages, from a program ------------------------------------------------------- */

static bool reply(struct client *c, const struct display_message *m) {
    return channel_send(c->channel, m, sizeof(*m), -1) == sizeof(*m);
}

/* Map pixels a program sent. They must be as big as it says, and sealed:
   otherwise it could shrink them later, and our next look at them would be
   our last. NULL if they are not. Closes nothing. */
static uint32_t *map_pixels(int fd, int width, int height) {
    struct stat st;
    if (fd < 0 || width < 1 || height < 1 || width > DISPLAY_MAX_SIDE || height > DISPLAY_MAX_SIDE) return NULL;
    size_t bytes = (size_t)width * (size_t)height * 4;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || !(seals & F_SEAL_SHRINK)) return NULL;
    if (fstat(fd, &st) < 0 || (uint64_t)st.st_size < bytes) return NULL;
    void *p = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
    return p == MAP_FAILED ? NULL : p;
}

static int window_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].channel >= 0 && clients[i].window && !clients[i].is_panel) n++;
    return n;
}

static bool open_window(struct client *c, struct display_message *m, int fd) {
    struct display_message answer = { .type = DISPLAY_OPENED, .error = EINVAL, .version = DISPLAY_VERSION };
    if (m->version > DISPLAY_VERSION) {         /* it may rely on what we do not have */
        answer.error = EOPNOTSUPP;
        return reply(c, &answer);
    }
    if (m->type == DISPLAY_OPEN && c->window == NULL && window_count() >= MAX_WINDOWS) {
        answer.error = EMFILE;
        return reply(c, &answer);
    }
    uint32_t *pixels = c->window || m->version < 1 ? NULL : map_pixels(fd, m->width, m->height);
    if (pixels) {
        errno = ENOMEM;
        c->is_panel = m->type == DISPLAY_PANEL;
        c->window = c->is_panel ? panel_add(c->channel, m, pixels) : window_add(c->channel, m, pixels);
        if (c->window) {
            answer.error = 0;
            answer.id = c->window->id;
        } else {
            answer.error = errno;
            munmap(pixels, (size_t)m->width * (size_t)m->height * 4);
        }
    }
    if (!reply(c, &answer)) return false;
    if (c->window) {
        /* Now the events, such as that it has the keys. */
        c->window->opened = true;
        send_waiting(c->window);
    }
    return true;
}

static void update_part(struct window *w, const struct display_message *m) {
    int64_t x0 = m->x, y0 = m->y, x1 = x0 + m->width, y1 = y0 + m->height;     /* no overflow */
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w->content.width) x1 = w->content.width;
    if (y1 > w->content.height) y1 = w->content.height;
    if (x1 <= x0 || y1 <= y0) return;
    struct rect part = { (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0) };
    w->content_old = w->content_old.w ? rect_union(w->content_old, part) : part;
    if (hidden(w)) return;
    add_damage(w->x + BORDER + (int)x0, w->y + TITLE_H + (int)y0, (int)(x1 - x0), (int)(y1 - y0));
}

/* For root (CAP_DISPLAY), and for the user whose desktop this is; but not for an app that
   does without some permission: we could be made to do that for it. */
static bool is_trusted(int channel) {
    struct channel_peer who;
    if (channel_peer(channel, &who) < 0 || who.denied) return false;
    return (who.caps & CAP_DISPLAY) || (who.uid == geteuid() && who.uid != 0);
}

static bool may_manage(const struct client *c) {
    return c->trusted;
}

/* What the panels ask, besides the list. An errno value, or 0. */
static int panel_request(struct client *c, struct display_message *m, struct display_message *done) {
    struct display_message line = { .type = DISPLAY_LINE };
    switch (m->type) {
    case DISPLAY_SCREEN:
        done->width = screen.width;
        done->height = screen.height;
        done->x = TOP_BAR;
        done->y = work_bottom();
        return 0;
    case DISPLAY_SHOW:
        if (m->id < PANEL_LAUNCHER || m->id >= PANELS) return EINVAL;
        if (m->id == PANEL_MENU && m->key == 1) place_menu(m->x, m->y);
        show_panel(m->id, m->key == 2 ? !panel_shows(m->id) : m->key == 1);
        return 0;
    case DISPLAY_START:
        hide_popups();
        start_command(m->text);
        return 0;
    case DISPLAY_NOTICES:
        for (int i = 0; notice_get(i, &line); i++) if (!reply(c, &line)) return EPIPE;
        return 0;
    case DISPLAY_DISMISS:
        return notice_dismiss(m->id, m->key == 1) || m->id == 0 ? 0 : ENOENT;
    case DISPLAY_SETTINGS:
        settings_reload();
        return 0;
    case DISPLAY_PANELS:
        for (int i = 0; panel_line(i, line.text, sizeof(line.text)); i++) if (!reply(c, &line)) return EPIPE;
        return 0;
    case DISPLAY_SESSION:
        if (m->key == SESSION_SLEEP) return desktop_sleep();
        if (m->key != SESSION_DONE && m->key != SESSION_RESTART && m->key != SESSION_SHUT_DOWN &&
            m->key != SESSION_TEXT_CONSOLE) return EINVAL;
        if (m->key == SESSION_TEXT_CONSOLE && geteuid() != 0) return EPERM;     /* it is a root shell */
        desktop_quit(m->key);                   /* the session manager does it once every window is closed */
        return 0;
    }
    return EINVAL;
}

static bool say_line(void *to, const char *text) {
    struct display_message line = { .type = DISPLAY_LINE };
    snprintf(line.text, sizeof(line.text), "%s", text);
    return reply(to, &line);
}

/* The windows command, and the panels. */
static bool manage(struct client *c, struct display_message *m) {
    struct display_message done = { .type = DISPLAY_DONE };
    struct window *w = window_with_id(m->id);
    if (login_screen && m->type >= DISPLAY_PANEL) {
        done.error = EPERM;
    } else if (!may_manage(c)) {
        done.error = EPERM;
    } else if (m->type == DISPLAY_LIST) {
        for (w = bottom; w; w = w->next) {
            struct display_message one = {
                .type = DISPLAY_WINDOW, .id = w->id, .x = w->x, .y = w->y,
                .width = w->content.width, .height = w->content.height,
                .flags = (w->resizable ? WINDOW_RESIZABLE : 0) | (w->minimised ? DISPLAY_MINIMISED : 0) |
                         (w == focus ? DISPLAY_FOCUSED : 0) | (w->zone == ZONE_FULL ? DISPLAY_MAXIMISED : 0),
                .key = w->workspace, .kind = w->owner ? w->owner->id : 0 };
            snprintf(one.text, DISPLAY_ICON_AT, "%s", w->title);
            snprintf(one.text + DISPLAY_ICON_AT, sizeof(one.text) - DISPLAY_ICON_AT, "%s", w->icon);
            if (!reply(c, &one)) return false;
        }
        done.key = workspace;
        done.flags = (panel_shows(PANEL_LAUNCHER) ? LIST_LAUNCHER : 0) | (panel_shows(PANEL_QUICK) ? LIST_QUICK : 0) |
                     (notices_unseen() ? LIST_NEWS : 0);
    } else if (m->type >= DISPLAY_SCREEN) {
        done.error = panel_request(c, m, &done);
    } else if (m->type == DISPLAY_STATS && m->key == 1) {
        if (login_screen) done.error = EPERM;
        else if (!bench(say_line, c)) return false;
    } else if (m->type == DISPLAY_STATS) {
        struct display_message line = { .type = DISPLAY_LINE };
        for (int i = 0; stats_line(i, line.text, sizeof(line.text)); i++) if (!reply(c, &line)) return false;
    } else if (m->type == DISPLAY_WORKSPACE && m->id == 0) {
        if (m->key < 0 || m->key >= WORKSPACES) done.error = EINVAL;
        else set_workspace(m->key);
    } else if (w == NULL) {
        done.error = ENOENT;
    } else if (m->type == DISPLAY_MINIMISE) {
        set_minimised(w, true);
    } else if (m->type == DISPLAY_RESTORE || m->type == DISPLAY_RAISE) {
        if (m->type == DISPLAY_RESTORE && !w->minimised) place_window(w, ZONE_FREE);
        show_window(w);
    } else if (m->type == DISPLAY_PLACE) {
        if (m->key < ZONE_FREE || m->key > ZONE_BOTTOM_RIGHT) done.error = EINVAL;
        else if (!place_window(w, (enum zone)m->key)) done.error = ENOTSUP;
        else show_window(w);
    } else if (m->type == DISPLAY_WORKSPACE) {
        if (m->key < 0 || m->key >= WORKSPACES) done.error = EINVAL;
        else move_to_workspace(w, m->key);
    } else if (m->type == DISPLAY_MOVE) {
        if (m->x < -DISPLAY_MAX_SIDE || m->x > DISPLAY_MAX_SIDE) done.error = EINVAL;
        else {
            w->zone = ZONE_FREE;
            w->has_goal = false;
            move_window(w, m->x, m->y);
        }
    } else if (m->type == DISPLAY_ASK_RESIZE) {
        if (!request_resize(w, m->width, m->height)) done.error = ENOTSUP;
    } else {
        done.error = EINVAL;
    }
    return reply(c, &done);
}

static bool clipboard_message(struct window *w, const struct display_message *m, int fd) {
    if (m->type == DISPLAY_PASTE) send_event(w, (struct window_event){ .type = EVENT_PASTE });
    else if (has_clipboard(w)) clipboard_put(fd, m->width, m->key == 1);
    return true;
}

/* The few messages that a panel's window understands. */
static bool panel_message(struct client *c, const struct display_message *m, int fd) {
    if (m->type == DISPLAY_UPDATE) {
        panel_update(c->window, (struct rect){ m->x, m->y, m->width, m->height });
        return true;
    }
    if (m->type == DISPLAY_DRAG) {
        drag_begin(c->window, m, fd);
        return true;
    }
    if (m->type == DISPLAY_ACCEPT) {
        drag_answer(c->window, m->id, m->key != 0);
        return true;
    }
    if (m->type == DISPLAY_COPY || m->type == DISPLAY_PASTE) return clipboard_message(c->window, m, fd);
    if (m->type != DISPLAY_RESIZE) return false;
    uint32_t *pixels = map_pixels(fd, m->width, m->height);
    if (pixels && panel_pixels(c->window, pixels, m->width, m->height)) return true;
    if (pixels) munmap(pixels, (size_t)m->width * (size_t)m->height * 4);
    return false;
}

/* ---- What an app may ask, also one that does without some permission ----
   What it says about itself counts for nothing: the kernel knows from which app's
   folder the program came that connected. */

#define APP_SETTINGS     ".settings"        /* in the home directory */
#define APP_SETTINGS_MAX 8192               /* bytes, of one app */

/* The installed app that has this channel, if it is of the user whose desktop this is. */
static bool app_of(const struct client *c, struct app_info *out) {
    struct channel_peer who;
    char folder[128];
    if (login_screen || channel_peer(c->channel, &who) < 0 || who.uid != geteuid() ||
        channel_app(c->channel, folder, sizeof(folder)) <= 0) return false;
    /* Anyone can make a folder with that name somewhere else. */
    return apps_find(strrchr(folder, '/') + 1, out) && strcmp(out->dir, folder) == 0;
}

static bool setting_name_ok(const char *name) {
    for (const char *p = name; *p; p++) if (!isalnum((unsigned char)*p) && !strchr(".-_", *p)) return false;
    return name[0] != '\0';
}

static bool setting_value_ok(const char *value) {
    size_t n = strlen(value);
    for (const char *p = value; *p; p++) if (iscntrl((unsigned char)*p)) return false;
    return n == 0 || (value[0] != ' ' && value[n - 1] != ' ');
}

/* An errno value, or 0. */
static int app_setting(const struct client *c, struct display_message *m) {
    struct app_info app;
    struct stat st;
    char file[sizeof(APP_SETTINGS) + APP_NAME_MAX], path[PATH_MAX], old[APP_SETTING_MAX];
    const char *home = getenv("HOME");
    char *name = m->text, *value = m->text + SETTING_VALUE_AT;
    if (!app_of(c, &app)) return EPERM;
    if (memchr(name, '\0', SETTING_VALUE_AT) == NULL || !setting_name_ok(name)) return EINVAL;
    snprintf(file, sizeof(file), APP_SETTINGS "/%s", app.name);
    bool there = setting_get(file, name, old, sizeof(old));
    if (m->key == SETTING_GET) {
        strcpy(value, old);
        return there ? 0 : ENOENT;
    }
    if ((m->key != SETTING_SET && m->key != SETTING_REMOVE) || !setting_value_ok(value)) return EINVAL;
    if (m->key == SETTING_SET && there && strcmp(old, value) == 0) return 0;
    if (home == NULL || snprintf(path, sizeof(path), "%s/" APP_SETTINGS, home) >= (int)sizeof(path)) return ENOENT;
    if (mkdir(path, 0700) < 0 && errno != EEXIST) return errno;     /* another user's apps have no business there */
    snprintf(path, sizeof(path), "%s/%s", home, file);
    if (m->key == SETTING_SET && stat(path, &st) == 0 && st.st_size > APP_SETTINGS_MAX) return ENOSPC;
    return setting_set(file, name, m->key == SETTING_SET ? value : NULL) < 0 ? errno : 0;
}

/* From an app that we do not trust: it cannot pass for another program. */
static void app_notice(const struct client *c, const struct display_message *m) {
    struct app_info app;
    struct channel_peer who;
    char title[NOTICE_TEXT_AT], text[DISPLAY_TEXT_MAX] = "";
    if (!app_of(c, &app) || channel_peer(c->channel, &who) < 0) return;
    snprintf(title, sizeof(title), "%s", m->text);
    bool same = title[0] == '\0' || strcmp(title, app.title) == 0;
    snprintf(text, NOTICE_TEXT_AT, "%s", app.title);
    snprintf(text + NOTICE_TEXT_AT, NOTICE_ICON_AT - NOTICE_TEXT_AT, "%s%s%.*s", same ? "" : title, same ? "" : ": ",
             NOTICE_ICON_AT - NOTICE_TEXT_AT - 1, m->text + NOTICE_TEXT_AT);
    snprintf(text + NOTICE_ICON_AT, sizeof(text) - NOTICE_ICON_AT, "%s", app.name);
    notice_add(who.pid, app.name, text);
}

/* False if the program broke the protocol: its channel is closed. */
static bool handle_message(struct client *c, struct display_message *m, int fd) {
    if (m->type == DISPLAY_OPEN) return open_window(c, m, fd);
    if (m->type == DISPLAY_PANEL) return may_manage(c) && open_window(c, m, fd);
    if (m->type >= DISPLAY_LIST) return manage(c, m);
    if (m->type == DISPLAY_NOTIFY) {
        struct channel_peer who;
        if (!may_manage(c)) app_notice(c, m);
        else if (channel_peer(c->channel, &who) == 0) notice_add(who.pid, NULL, m->text);
        return true;
    }
    if (m->type == DISPLAY_SETTING) {
        m->error = app_setting(c, m);
        m->type = DISPLAY_ANSWER;
        return reply(c, m);
    }
    if (c->window == NULL) return false;
    if (c->is_panel) return panel_message(c, m, fd);
    if (m->type == DISPLAY_UPDATE) {
        update_part(c->window, m);
        return true;
    }
    if (m->type == DISPLAY_RESIZE) {
        uint32_t *pixels = map_pixels(fd, m->width, m->height);
        if (pixels) replace_pixels(c->window, pixels, m->width, m->height);
        return pixels != NULL;
    }
    if (m->type == DISPLAY_COPY || m->type == DISPLAY_PASTE) return clipboard_message(c->window, m, fd);
    if (m->type == DISPLAY_TITLE) {
        set_title(c->window, m->text);
        return true;
    }
    if (m->type == DISPLAY_ICON) {
        snprintf(c->window->icon, sizeof(c->window->icon), "%s", m->text);
        damage_frame(c->window);
        windows_changed();
        return true;
    }
    if (m->type == DISPLAY_FRAME) {
        c->window->wants_frame = true;
        return true;
    }
    if (m->type == DISPLAY_DRAG) {
        drag_begin(c->window, m, fd);
        return true;
    }
    if (m->type == DISPLAY_ACCEPT) {
        drag_answer(c->window, m->id, m->key != 0);
        return true;
    }
    return false;
}

static void drop_client(struct client *c) {
    if (c->window && c->is_panel) panel_remove(c->window);
    else if (c->window) window_remove(c->window);
    close(c->channel);
    c->channel = -1;
    c->window = NULL;
    c->is_panel = false;
}

static void read_client(struct client *c) {
    for (int i = 0; i < MESSAGES_A_TURN; i++) {
        struct display_message m;
        bool slow = false;
        int fd = -1;
        ssize_t n = channel_receive(c->channel, &m, sizeof(m), &fd);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        bool ok = n == sizeof(m);               /* 0: the program has gone */
        if (ok) {
            m.text[sizeof(m.text) - 1] = '\0';
            slow = m.type == DISPLAY_SETTING;
            ok = handle_message(c, &m, fd);
        }
        if (fd >= 0) close(fd);                 /* a mapping keeps what it needs */
        if (!ok) {
            drop_client(c);
            return;
        }
        if (slow) return;                       /* it went to the disk: now the others */
    }
}

/* A program that somebody left running must not put a window on the login
   screen: it could ask for a password there. */
static bool welcome(int channel) {
    struct channel_peer who;
    return !login_screen || (channel_peer(channel, &who) == 0 && who.uid == 0);
}

/* A place for one more client, or NULL. If all are taken, it is that of one without a
   window: of an app before a program that may manage windows, then the oldest. Such a
   program is given time to say what it wants, and an app cannot drive it out at all. */
static struct client *place_for(bool trusted) {
    struct client *place = NULL;
    int64_t old = now_us() - CLIENT_US;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->channel < 0) return c;
        if (c->window || (c->trusted && (!trusted || c->since > old))) continue;
        if (place == NULL || c->trusted < place->trusted ||
            (c->trusted == place->trusted && c->since < place->since)) place = c;
    }
    return place;
}

bool clients_have_room(void) {
    return place_for(true) != NULL;
}

/* So many at a time: a program whose place somebody else got may be back at the door
   before we look again, so until nobody is there could be for ever. */
static void accept_clients(void) {
    for (int i = 0; i < MAX_CLIENTS && clients_have_room(); i++) {   /* the rest wait at the door */
        int channel = channel_accept(listener);
        if (channel < 0) return;
        bool trusted = is_trusted(channel);
        struct client *c = welcome(channel) ? place_for(trusted) : NULL;
        if (c && fcntl(channel, F_SETFL, O_NONBLOCK) == 0) {
            if (c->channel >= 0) drop_client(c);
            *c = (struct client){ .channel = channel, .trusted = trusted, .since = now_us() };
        } else close(channel);                    /* the program sees it closed */
    }
}

int clients_poll(struct pollfd *fds) {
    int n = 0;
    fds[n++] = (struct pollfd){ .fd = listener, .events = clients_have_room() ? POLLIN : 0 };
    for (int i = 0; i < MAX_CLIENTS; i++) {
        struct client *c = &clients[i];
        if (c->channel < 0) continue;
        bool behind = c->window && c->window->opened && c->window->event_count > 0;
        fds[n++] = (struct pollfd){ .fd = c->channel, .events = (short)(POLLIN | (behind ? POLLOUT : 0)) };
    }
    return n;
}

void clients_handle(const struct pollfd *fds, int count) {
    for (int f = 1; f < count; f++) {
        if (fds[f].revents == 0) continue;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->channel != fds[f].fd) continue;
            if (c->window && (fds[f].revents & POLLOUT)) send_waiting(c->window);
            if (fds[f].revents & (POLLIN | POLLHUP)) read_client(c);
            break;
        }
    }
    if (fds[0].revents) accept_clients();       /* last: a new channel may reuse a number */
}
