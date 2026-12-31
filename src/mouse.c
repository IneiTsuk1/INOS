#include "suspend.h"
#include "acpi.h"
#include "mouse.h"
#include "print.h"
#include "timer.h"
#include "io.h"
#include "irq.h"
#include "lock.h"

/* The PS/2 controller (an "8042") has two ports: the keyboard, and an
   auxiliary port for the mouse. Both send their bytes through port 0x60;
   the status register says whose byte is waiting. */
#define PS2_DATA    0x60
#define PS2_STATUS  0x64            /* reading 0x64 gives the status ... */
#define PS2_COMMAND 0x64            /* ... writing it sends a command    */

#define STATUS_OUTPUT_FULL 0x01     /* a byte is waiting for us in 0x60  */
#define STATUS_INPUT_FULL  0x02     /* the controller has not taken our last byte yet */
#define STATUS_FROM_MOUSE  0x20     /* the waiting byte came from the mouse */

#define CMD_READ_CONFIG   0x20
#define CMD_WRITE_CONFIG  0x60
#define CMD_DISABLE_MOUSE 0xA7
#define CMD_ENABLE_MOUSE  0xA8      /* switch the auxiliary port on      */
#define CMD_DISABLE_KEYBOARD 0xAD
#define CMD_TO_MOUSE      0xD4      /* the next byte goes to the mouse   */

#define CONFIG_KEYBOARD_IRQ 0x01
#define CONFIG_MOUSE_IRQ   0x02     /* raise IRQ 12 for mouse bytes      */
#define CONFIG_MOUSE_CLOCK 0x20     /* set: the mouse port's clock is off */

#define MOUSE_SET_DEFAULTS 0xF6
#define MOUSE_ENABLE       0xF4     /* start sending movement packets    */
#define MOUSE_GET_ID       0xF2
#define MOUSE_SET_RATE     0xF3     /* packets a second: the next byte   */
#define MOUSE_RESET        0xFF
#define MOUSE_ACK          0xFA
#define MOUSE_RESEND       0xFE     /* say that again */
#define MOUSE_TEST_PASSED  0xAA     /* after a reset, and then its ID, 0 */

#define ANSWER_MS 200               /* how long a mouse may think: as in Linux */
#define RESET_MS  2000              /* ... and test itself after a reset       */

static int screen_width, screen_height;
static int x, y;
static uint8_t buttons;

/* Movements wait here until mouse_poll takes them. */
#define QUEUE_SIZE 64
static struct mouse_event queue[QUEUE_SIZE];
static uint32_t head, tail;
static mouse_sink_fn sink;             /* gets the events instead; under mouse_lock */
static struct lock mouse_lock;      /* the IRQ may run on another CPU than mouse_poll */

/* ---- QEMU's absolute pointer, the "vmmouse" -----------------------------
   A PS/2 mouse only reports movements, so QEMU must capture ("grab") the
   host's pointer to turn it into movements, and on some hosts (WSLg on
   Windows, some Wayland desktops) that does not work: the pointer never
   moves. QEMU also offers VMware's absolute pointer: we read where the
   host's pointer is, as a position, and nothing has to be captured. It is
   reached through a "backdoor" I/O port, and still uses the PS/2 mouse's
   IRQ 12 to say that something happened. */
#define VMMOUSE_PORT         0x5658
#define VMMOUSE_MAGIC        0x564D5868u    /* "VMXh" */
#define VMMOUSE_GETVERSION   10
#define VMMOUSE_DATA         39             /* read queued words           */
#define VMMOUSE_STATUS       40             /* how many words are queued   */
#define VMMOUSE_COMMAND      41
#define VMMOUSE_ENABLE       0x45414552u
#define VMMOUSE_ABSOLUTE     0x53424152u
#define VMMOUSE_VERSION_ID   0x3442554au
#define VMMOUSE_ERROR        0xFFFF0000u
#define VMMOUSE_LEFT         0x20
#define VMMOUSE_RIGHT        0x10
#define VMMOUSE_MIDDLE       0x08

static bool absolute;               /* the vmmouse is on: positions come from it */

/* One backdoor call: EAX holds the magic, ECX the command, EBX its
   argument, DX the port. An `in` from that port is caught by the
   hypervisor, which puts its answers in EAX to EDX. */
struct vm_answer { uint32_t a, b, c, d; };

static struct vm_answer vmmouse_call(uint32_t command, uint32_t argument) {
    struct vm_answer r = { VMMOUSE_MAGIC, argument, command, VMMOUSE_PORT };
    /* The backdoor may write ESI and EDI too, and a 32-bit write clears
       the top half of the register: say so, or the compiler may keep a
       pointer there across the call. (It did once the kernel became
       position independent, item 75: a mouse click then wrote through a
       pointer cut to 32 bits.) */
    __asm__ volatile ("inl %%dx, %%eax"
                      : "+a"(r.a), "+b"(r.b), "+c"(r.c), "+d"(r.d) : : "rsi", "rdi", "memory");
    return r;
}

/* Is the vmmouse there? Turn it on, and ask for positions. On a real PC
   nothing answers the port: EAX comes back all ones and EBX unchanged. */
static bool vmmouse_init(void) {
    struct vm_answer r = vmmouse_call(VMMOUSE_GETVERSION, 0);
    if (r.b != VMMOUSE_MAGIC || r.a == 0xFFFFFFFFu) return false;
    vmmouse_call(VMMOUSE_COMMAND, VMMOUSE_ENABLE);
    if ((vmmouse_call(VMMOUSE_STATUS, 0).a & 0xFFFF) == 0) return false;
    if (vmmouse_call(VMMOUSE_DATA, 1).a != VMMOUSE_VERSION_ID) return false;
    vmmouse_call(VMMOUSE_COMMAND, VMMOUSE_ABSOLUTE);
    return true;
}

static void queue_event(int wheel);

/* Take every position the vmmouse has queued: 4 words each, buttons and
   flags, then X and Y from 0 to 0xFFFF across the window, then the wheel. */
static void vmmouse_read(void) {
    for (int i = 0; i < 16; i++) {      /* a bounded loop, in an interrupt */
        uint32_t status = vmmouse_call(VMMOUSE_STATUS, 0).a;
        if ((status & VMMOUSE_ERROR) == VMMOUSE_ERROR || (status & 0xFFFF) < 4) return;
        struct vm_answer r = vmmouse_call(VMMOUSE_DATA, 4);
        x = (int)((uint64_t)(r.b & 0xFFFF) * (uint64_t)screen_width / 0x10000);
        y = (int)((uint64_t)(r.c & 0xFFFF) * (uint64_t)screen_height / 0x10000);
        buttons = (uint8_t)(((r.a & VMMOUSE_LEFT) ? MOUSE_LEFT : 0) |
                            ((r.a & VMMOUSE_RIGHT) ? MOUSE_RIGHT : 0) |
                            ((r.a & VMMOUSE_MIDDLE) ? MOUSE_MIDDLE : 0));
        queue_event((int8_t)r.d);
    }
}

/* What was said at the start, for the report: a touchpad that does not work is
   on a PC that we do not have. */
static struct { bool sent; uint8_t byte; } said[64];
static int said_count;

static void note(bool sent, uint8_t byte) {
    if (said_count == sizeof(said) / sizeof(said[0])) return;
    said[said_count].sent = sent;
    said[said_count++].byte = byte;
}

/* Wait (a little, not for ever) until we may write. */
static bool can_write(void) {
    for (int i = 0; i < 100000; i++) {
        if (!(inb(PS2_STATUS) & STATUS_INPUT_FULL)) return true;
    }
    return false;
}

static void controller_command(uint8_t command) {
    can_write();
    outb(PS2_COMMAND, command);
}

/* The next byte from the mouse, or from the controller or keyboard. A byte of
   the other kind is thrown away: a key that is let go while we wait is no answer. */
static bool read_byte(bool from_mouse, uint32_t ms, uint8_t *byte) {
    uint64_t end = timer_ticks() + ms / 10 + 2;             /* a tick is 10 ms */
    do {
        uint8_t status = inb(PS2_STATUS);
        if (!(status & STATUS_OUTPUT_FULL)) continue;
        *byte = inb(PS2_DATA);
        if (!!(status & STATUS_FROM_MOUSE) == from_mouse) return true;
    } while (timer_ticks() < end);
    return false;
}

static void throw_away(void) {
    for (int i = 0; i < 64 && (inb(PS2_STATUS) & STATUS_OUTPUT_FULL); i++) inb(PS2_DATA);
}

static bool mouse_answer(uint32_t ms, uint8_t *byte) {
    if (!read_byte(true, ms, byte)) return false;
    note(false, *byte);
    return true;
}

/* Send one byte to the mouse and wait for its "got it" (0xFA). */
static bool mouse_command(uint8_t byte) {
    for (int attempt = 0; attempt < 3; attempt++) {
        controller_command(CMD_TO_MOUSE);
        can_write();
        outb(PS2_DATA, byte);
        note(true, byte);
        uint8_t answer;
        do {
            if (!mouse_answer(ANSWER_MS, &answer)) return false;
        } while (answer != MOUSE_ACK && answer != MOUSE_RESEND);   /* left from before */
        if (answer == MOUSE_ACK) return true;
    }
    return false;
}

/* Bring it to a known state. The firmware may have used a touchpad in a way of
   its maker's, which only a reset ends for sure. */
static bool mouse_reset(void) {
    uint8_t answer, id;
    if (mouse_command(MOUSE_RESET) && mouse_answer(RESET_MS, &answer) && answer == MOUSE_TEST_PASSED &&
        mouse_answer(ANSWER_MS, &id)) return true;
    throw_away();
    return mouse_command(MOUSE_SET_DEFAULTS);
}

/* FocalTech's touchpads stop working as a mouse when they are asked for another
   rate, and so for a wheel. Linux knows them by these names too. */
static bool only_plain(void) {
    return acpi_names_device("FLT0101") || acpi_names_device("FLT0102") || acpi_names_device("FLT0103");
}

/* A movement packet is 3 bytes:
     byte 0: bit 0 left, bit 1 right, bit 2 middle button, bit 3 always 1,
             bit 4 X is negative, bit 5 Y is negative, bits 6-7 overflow
     byte 1: X movement, the low 8 bits of a 9-bit number
     byte 2: Y movement, the same, with up as positive */
/* A mouse with a wheel sends a fourth byte: the wheel's steps, down as
   positive. It only does so once asked, in an odd way (wheel_init). */
static uint8_t packet[4];
static int packet_size = 3;
static int got;                     /* bytes of the packet so far */

static void mouse_irq(void) {
    uint8_t status = inb(PS2_STATUS);
    if (!(status & STATUS_OUTPUT_FULL) || !(status & STATUS_FROM_MOUSE)) return;
    uint8_t byte = inb(PS2_DATA);

    /* Bit 3 of the first byte is always set. If a byte was ever lost, the
       next "first" byte may really be a movement byte: wait for one with
       bit 3 set, to get back in step. */
    if (got == 0 && !(byte & 0x08)) return;
    packet[got++] = byte;
    if (got < packet_size) return;
    got = 0;
    if (absolute) {
        /* The packet only says "something happened": read the vmmouse. */
        lock_acquire(&mouse_lock);
        vmmouse_read();
        lock_release(&mouse_lock);
        return;
    }
    if (packet[0] & 0xC0) return;   /* it moved too far to count: skip it */

    /* Put the sign bit in front of the 8 bits, making -256 .. 255. */
    int dx = packet[1] - ((packet[0] << 4) & 0x100);
    int dy = packet[2] - ((packet[0] << 3) & 0x100);

    lock_acquire(&mouse_lock);
    x += dx;
    y -= dy;                        /* the mouse says up; the screen counts down */
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= screen_width) x = screen_width - 1;
    if (y >= screen_height) y = screen_height - 1;
    buttons = packet[0] & 0x07;
    /* The low 4 bits are the wheel, signed (on a 5-button mouse the next two
       are buttons, but we did not ask for that kind of packet). */
    queue_event(packet_size == 4 ? ((packet[3] & 0x0F) ^ 8) - 8 : 0);
    lock_release(&mouse_lock);
}

/* Queue the current position and buttons. Called with mouse_lock held. */
static void queue_event(int wheel) {
    if (wheel < -100) wheel = -100;
    if (wheel > 100) wheel = 100;
    /* The press that wakes the machine is for nobody else: that button counts as
       up until it is let go. */
    static uint8_t before, waking;
    uint8_t pressed = buttons & ~before;
    before = buttons;
    if (pressed && suspend_input("a mouse button was pressed")) waking |= pressed;
    waking &= buttons;
    struct mouse_event e = { x, y, buttons & ~waking, (int8_t)wheel };
    if (sink && sink(&e)) return;
    uint32_t next = (head + 1) % QUEUE_SIZE;
    if (next != tail) {             /* full: drop it, the next one has the position too */
        queue[head] = e;
        head = next;
    }
}

/* Microsoft's way to switch the wheel on: set the sample rate to 200, 100
   and then 80. An old mouse just does that; a mouse with a wheel then
   answers 3 when asked what it is, and sends 4 bytes from there on. */
static bool wheel_init(void) {
    static const uint8_t knock[] = { 200, 100, 80 };
    for (int i = 0; i < 3; i++) {
        if (!mouse_command(MOUSE_SET_RATE) || !mouse_command(knock[i])) return false;
    }
    uint8_t id;
    bool wheel = mouse_command(MOUSE_GET_ID) && mouse_answer(ANSWER_MS, &id) && id == 3;
    mouse_command(MOUSE_SET_RATE);                  /* the usual rate again */
    mouse_command(100);
    return wheel;
}

static bool present;

bool mouse_present(void) {
    return present;
}

bool mouse_init(int width, int height) {
    screen_width = width;
    screen_height = height;
    x = width / 2;
    y = height / 2;

    if (inb(PS2_STATUS) == 0xFF) return false;              /* no controller */

    /* Both ports quiet, and nothing left over: then the next byte is the
       controller's answer. keyboard_init switches the keyboard's on again. */
    controller_command(CMD_DISABLE_KEYBOARD);
    controller_command(CMD_DISABLE_MOUSE);
    can_write();
    throw_away();
    controller_command(CMD_READ_CONFIG);
    uint8_t config;
    if (!read_byte(false, ANSWER_MS, &config)) return false;
    config &= ~(CONFIG_MOUSE_CLOCK | CONFIG_MOUSE_IRQ | CONFIG_KEYBOARD_IRQ);  /* clock on, no IRQs yet */
    controller_command(CMD_WRITE_CONFIG);
    can_write();
    outb(PS2_DATA, config);
    controller_command(CMD_ENABLE_MOUSE);

    /* Talk to the mouse with its IRQ off, so the answers wait for us in
       0x60 instead of going to mouse_irq. */
    if (!mouse_reset()) return false;
    if (!only_plain() && wheel_init()) packet_size = 4;
    if (!mouse_command(MOUSE_ENABLE)) return false;

    absolute = vmmouse_init();      /* QEMU's absolute pointer, if it is there */
    throw_away();
    /* The handler first: a byte that comes before it is there would never be
       taken, and the controller sends no other until it is. */
    irq_register(12, mouse_irq);                    /* IRQ 12 is the mouse */
    controller_command(CMD_WRITE_CONFIG);
    can_write();
    outb(PS2_DATA, config | CONFIG_MOUSE_IRQ);
    present = true;
    return true;
}

void mouse_show(void) {
    kprintf("PS/2 mouse or touchpad: %s", !present ? "none answered" : absolute ? "QEMU's absolute pointer" :
            packet_size == 4 ? "ready, with a wheel" : "ready");
    kprintf("\nSaid at the start (> to it, < from it):");
    for (int i = 0; i < said_count; i++) kprintf(" %c%02x", said[i].sent ? '>' : '<', said[i].byte);
    kprintf("\n");
}

void mouse_set_screen(int width, int height) {
    lock_acquire(&mouse_lock);
    screen_width = width;
    screen_height = height;
    if (x >= width) x = width - 1;
    if (y >= height) y = height - 1;
    lock_release(&mouse_lock);
}

void mouse_move(int dx, int dy, int wheel, uint8_t new_buttons) {
    lock_acquire(&mouse_lock);
    x += dx;
    y += dy;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= screen_width) x = screen_width - 1;
    if (y >= screen_height) y = screen_height - 1;
    buttons = new_buttons & 0x07;
    queue_event(wheel);
    lock_release(&mouse_lock);
}

void mouse_where(int *x_out, int *y_out) {
    lock_acquire(&mouse_lock);
    *x_out = x;
    *y_out = y;
    lock_release(&mouse_lock);
}

void mouse_set_sink(mouse_sink_fn new_sink) {
    lock_acquire(&mouse_lock);
    sink = new_sink;
    lock_release(&mouse_lock);
}

bool mouse_poll(struct mouse_event *e) {
    lock_acquire(&mouse_lock);
    bool have = head != tail;
    if (have) {
        *e = queue[tail];
        tail = (tail + 1) % QUEUE_SIZE;
    }
    lock_release(&mouse_lock);
    return have;
}

bool mouse_absolute(void) {
    return absolute;
}
