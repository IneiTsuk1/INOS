/* apitest: checks that programs built long ago still work on this desktop.
   It speaks each version of the display protocol as those programs do: with
   the numbers written out here, not taken from display_protocol.h, because
   a change there must not change what is checked. If a line fails, do not
   change this file: change the protocol back (docs/gui-api.md). */
#include "libc.h"
#include "gui.h"
#include "ui.h"
#include "display_protocol.h"
#include "fcntl.h"
#include "poll.h"
#include "sys/mman.h"

/* A message is 48 numbers of 4 bytes. The text is the last 30. */
enum { TYPE, ERROR, ID, FLAGS, X, Y, WIDTH, HEIGHT, EVENT, KEY, BUTTONS, MODIFIERS, WHEEL, VERSION, KIND,
       TEXT = 18, NUMBERS = 48 };
#define PLACE(field, number) \
    _Static_assert(offsetof(struct display_message, field) == 4 * (number), "a field of the protocol moved: " #field)
PLACE(type, TYPE); PLACE(error, ERROR); PLACE(id, ID); PLACE(flags, FLAGS); PLACE(x, X); PLACE(y, Y);
PLACE(width, WIDTH); PLACE(height, HEIGHT); PLACE(event, EVENT); PLACE(key, KEY); PLACE(buttons, BUTTONS);
PLACE(modifiers, MODIFIERS); PLACE(wheel, WHEEL); PLACE(version, VERSION); PLACE(kind, KIND); PLACE(text, TEXT);
_Static_assert(sizeof(struct display_message) == 4 * NUMBERS, "the protocol's message changed size");

#define SAME(name, number) _Static_assert((name) == (number), #name " changed")
SAME(DISPLAY_OPEN, 1); SAME(DISPLAY_UPDATE, 2); SAME(DISPLAY_RESIZE, 3); SAME(DISPLAY_COPY, 4);
SAME(DISPLAY_PASTE, 5); SAME(DISPLAY_TITLE, 6); SAME(DISPLAY_DRAG, 7); SAME(DISPLAY_ACCEPT, 8);
SAME(DISPLAY_ICON, 9); SAME(DISPLAY_FRAME, 10); SAME(EVENT_FRAME, 12);       /* version 2 */
SAME(DISPLAY_NOTIFY, 11); SAME(EVENT_THEME, 13);      /* version 3 */
SAME(DISPLAY_SETTING, 12); SAME(DISPLAY_ANSWER, 52);    /* version 4 */
SAME(NOTICE_TEXT_AT, 32); SAME(NOTICE_ICON_AT, 104);
SAME(DISPLAY_OPENED, 50); SAME(DISPLAY_EVENT, 51);
SAME(EVENT_KEY, 1); SAME(EVENT_MOUSE, 2); SAME(EVENT_CLOSE, 3); SAME(EVENT_RESIZE, 4); SAME(EVENT_FOCUS, 5);
SAME(EVENT_WHEEL, 6); SAME(EVENT_PASTE, 7); SAME(EVENT_DRAG, 8); SAME(EVENT_DRAG_LEAVE, 9); SAME(EVENT_DROP, 10);
SAME(EVENT_DRAG_END, 11);
SAME(WINDOW_RESIZABLE, 1); SAME(WINDOW_BEHIND, 2); SAME(WINDOW_DIALOG, 4);
SAME(DRAG_TEXT, 1); SAME(DRAG_FILES, 2); SAME(DRAG_TAB, 4);
SAME(MOUSE_LEFT, 1); SAME(MOUSE_RIGHT, 2); SAME(MOUSE_MIDDLE, 4);
SAME(INPUT_SHIFT, 1); SAME(INPUT_CTRL, 2); SAME(INPUT_ALT, 4);
SAME(KEY_UP, 0x80); SAME(KEY_DOWN, 0x81); SAME(KEY_LEFT, 0x82); SAME(KEY_RIGHT, 0x83); SAME(KEY_HOME, 0x84);
SAME(KEY_END, 0x85); SAME(KEY_DELETE, 0x86); SAME(KEY_PAGE_UP, 0x87); SAME(KEY_PAGE_DOWN, 0x88);
SAME(KEY_F2, 0x8A); SAME(KEY_F5, 0x8B);
SAME(CLIPBOARD_MAX, 1 << 20);

static int failures;

static void check(const char *what, bool ok) {
    printf("apitest: %s %s\n", ok ? "ok    " : "FAILED", what);
    if (!ok) failures++;
}

static int memory_of(size_t bytes) {
    int fd = shm_open("/apitest", O_RDWR | O_CREAT | O_EXCL, 0600);
    shm_unlink("/apitest");
    ftruncate(fd, (off_t)bytes);
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    return fd;
}

static bool say(int channel, const int32_t *m, int fd) {
    bool ok = channel_send(channel, m, 4 * NUMBERS, fd) == 4 * NUMBERS;
    if (fd >= 0) close(fd);
    return ok;
}

/* Wait for a message of this type, and with it for this event (0: any). */
static bool hear(int channel, int32_t *m, int type, int event) {
    for (;;) {
        struct pollfd p = { .fd = channel, .events = POLLIN };
        int fd = -1;
        if (poll(&p, 1, 2000) <= 0) return false;
        if (channel_receive(channel, m, 4 * NUMBERS, &fd) != 4 * NUMBERS) return false;
        if (fd >= 0) close(fd);
        if (m[TYPE] == type && (event == 0 || m[EVENT] == event)) return true;
    }
}

/* Open a 100 x 60 window as version `version` would. The channel. */
static int open_as(int version, int32_t *answer) {
    int32_t m[NUMBERS] = { [TYPE] = 1, [FLAGS] = 1, [X] = -1, [WIDTH] = 100, [HEIGHT] = 60, [VERSION] = version };
    strcpy((char *)&m[TEXT], "old program");
    int channel = channel_connect("/display");
    if (!say(channel, m, memory_of(100 * 60 * 4)) || !hear(channel, answer, 50, 0)) answer[ERROR] = -1;
    return channel;
}

int main(void) {
    int32_t m[NUMBERS] = { 0 };
    int channel = open_as(1, m), id = m[ID];
    if (channel < 0) {
        printf("apitest: no desktop (type desktop first)\n");
        return 1;
    }
    check("a version 1 program opens a window", m[ERROR] == 0 && id > 0 && m[VERSION] >= 1);
    check("and is told that it has the keys", hear(channel, m, 51, 5) && m[KEY] == 1);
    check("it shows a part", say(channel, (int32_t[NUMBERS]){ [TYPE] = 2, [WIDTH] = 10, [HEIGHT] = 10 }, -1));
    check("takes another size", say(channel, (int32_t[NUMBERS]){ [TYPE] = 3, [WIDTH] = 120, [HEIGHT] = 70 },
                                    memory_of(120 * 70 * 4)));
    int32_t title[NUMBERS] = { [TYPE] = 6 };
    strcpy((char *)&title[TEXT], "old, renamed");
    say(channel, title, -1);
    say(channel, (int32_t[NUMBERS]){ [TYPE] = 4, [WIDTH] = 5 }, memory_of(4096));
    say(channel, (int32_t[NUMBERS]){ [TYPE] = 5 }, -1);
    check("copies and pastes", hear(channel, m, 51, 7) && m[WIDTH] == 5);
    say(channel, (int32_t[NUMBERS]){ [TYPE] = 7, [WIDTH] = 5, [KIND] = 1 }, memory_of(4096));
    check("is told when it cannot drag", hear(channel, m, 51, 11) && m[KEY] == 0);
    int manager = channel_connect("/display");
    bool there = false;
    say(manager, (int32_t[NUMBERS]){ [TYPE] = 100 }, -1);
    while (hear(manager, m, 150, 0)) {
        if (m[ID] != id) continue;
        there = m[WIDTH] == 120 && m[HEIGHT] == 70 && strcmp((char *)&m[TEXT], "old, renamed") == 0;
        break;
    }
    check("and is listed with its new size and title", there);
    close(manager);
    close(channel);

    channel = open_as(2, m);
    check("a version 2 program opens a window", m[ERROR] == 0 && m[VERSION] >= 2);
    int32_t icon[NUMBERS] = { [TYPE] = 9 };
    strcpy((char *)&icon[TEXT], "clock");
    say(channel, icon, -1);
    say(channel, (int32_t[NUMBERS]){ [TYPE] = 10 }, -1);
    check("chooses its icon, and is told when to draw", hear(channel, m, 51, 12));

    int newer = open_as(3, m);
    check("a version 3 program opens a window", m[ERROR] == 0 && m[VERSION] >= 3);
    manager = channel_connect("/display");
    say(manager, (int32_t[NUMBERS]){ [TYPE] = 118 }, -1);               /* the settings changed */
    check("and is told about new colours", hear(newer, m, 51, 13));
    close(newer);
    say(channel, (int32_t[NUMBERS]){ [TYPE] = 10 }, -1);
    bool told = false;
    while (hear(channel, m, 51, 0) && m[EVENT] != 12) told |= m[EVENT] > 12;
    check("which one of version 2 does not know, and is not told", !told && m[EVENT] == 12);
    close(channel);
    int32_t notice[NUMBERS] = { [TYPE] = 11, [VERSION] = 3 };
    strcpy((char *)&notice[TEXT], "apitest");
    strcpy((char *)&notice[TEXT] + 32, "without a window");
    channel = channel_connect("/display");
    say(channel, notice, -1);
    close(channel);                                                     /* at once: it still arrives */
    usleep(200000);                                                     /* the desktop may hear the manager first */
    say(manager, (int32_t[NUMBERS]){ [TYPE] = 114 }, -1);
    check("a notification is kept", hear(manager, m, 151, 0) && strcmp((char *)&m[TEXT], "apitest") == 0 &&
          strcmp((char *)&m[TEXT] + 32, "without a window") == 0);
    close(manager);

    channel = open_as(4, m);
    check("a version 4 program opens a window", m[ERROR] == 0 && m[VERSION] >= 4);
    close(channel);
    int32_t setting[NUMBERS] = { [TYPE] = 12, [VERSION] = 4, [KEY] = 0 };
    strcpy((char *)&setting[TEXT], "size");
    channel = channel_connect("/display");
    say(channel, setting, -1);
    check("asks for a setting, which only apps have", hear(channel, m, 52, 0) && m[ERROR] == EPERM);
    close(channel);

    close(open_as(5, m));
    check("a version 5 program opens a window", m[ERROR] == 0 && m[VERSION] >= 5);

    close(open_as(DISPLAY_VERSION + 1, m));
    check("a newer program is told that this desktop is too old", m[ERROR] == EOPNOTSUPP && m[VERSION] == DISPLAY_VERSION);
    close(open_as(0, m));
    check("a program without a version is refused", m[ERROR] == EINVAL);
    printf("apitest: %s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
