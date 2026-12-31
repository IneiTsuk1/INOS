#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "keyboard.h"
#include "io.h"
#include "irq.h"
#include "thread.h"
#include "lock.h"
#include "suspend.h"
#include "inos/abi.h"

#define KEYBOARD_DATA 0x60

/* Scan code set 1, as sent by the PC keyboard controller: the character for
   each key, without and with Shift. 0 means "no character". Scan code 0x56
   is the extra key next to left Shift that UK and other European keyboards
   have. Characters outside ASCII, such as the pound sign, are left out. */
#define MAP_SIZE 0x57
#if KEYBOARD_UK
static const char normal_map[MAP_SIZE] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0,   'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0,   '#', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
    '*', 0,   ' ',
    [0x56] = '\\',
};
static const char shift_map[MAP_SIZE] = {
    0,   27,  '!', '"', 0,   '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0,   'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '@', 0,
    0,   '~', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
    '*', 0,   ' ',
    [0x56] = '|',
};
#else
static const char normal_map[MAP_SIZE] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0,   'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0,   '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
    '*', 0,   ' ',
    [0x56] = '\\',
};
static const char shift_map[MAP_SIZE] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t', 'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0,   'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
    0,   '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
    '*', 0,   ' ',
    [0x56] = '|',
};
#endif

#define CAPS_LOCK 0x39              /* these are usages, not scan codes */
#define USAGE_F2 0x3B
#define USAGE_F5 0x3E
#define USAGE_LEFT_CTRL 0xE0        /* the 8 modifiers are 0xE0 to 0xE7 */
#define USAGE_LEFT_WINDOWS 0xE3
#define USAGE_RIGHT_WINDOWS 0xE7

#define EXTENDED 0xE0   /* comes before the scan code of arrow keys and others */
#define RELEASED 0x80   /* this bit is set when the key is let go */

/* The USB HID usage of each scan code, and of those after an E0 byte. */
static const uint8_t usages[0x59] = {
    0,    0x29, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2D, 0x2E, 0x2A,
    0x2B, 0x14, 0x1A, 0x08, 0x15, 0x17, 0x1C, 0x18, 0x0C, 0x12, 0x13, 0x2F, 0x30, 0x28,
    0xE0, 0x04, 0x16, 0x07, 0x09, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x33, 0x34, 0x35,
    0xE1, 0x31, 0x1D, 0x1B, 0x06, 0x19, 0x05, 0x11, 0x10, 0x36, 0x37, 0x38, 0xE5,
    0x55, 0xE2, 0x2C, 0x39,
    0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F, 0x40, 0x41, 0x42, 0x43,     /* F1 to F10 */
    0x53, 0x47,
    0x5F, 0x60, 0x61, 0x56, 0x5C, 0x5D, 0x5E, 0x57, 0x59, 0x5A, 0x5B, 0x62, 0x63,   /* keypad */
    [0x56] = 0x64, 0x44, 0x45,                                      /* the extra key, F11, F12 */
};
static const uint8_t extended_usages[0x5E] = {
    [0x1C] = 0x58, [0x1D] = 0xE4, [0x35] = 0x54, [0x37] = 0x46, [0x38] = 0xE6, [0x47] = 0x4A,
    [0x48] = 0x52, [0x49] = 0x4B, [0x4B] = 0x50, [0x4D] = 0x4F, [0x4F] = 0x4D, [0x50] = 0x51,
    [0x51] = 0x4E, [0x52] = 0x49, [0x53] = 0x4C, [0x5B] = 0xE3, [0x5C] = 0xE7, [0x5D] = 0x65,
};

/* Which keys are down on the PS/2 keyboard: a bit for each usage. */
static uint8_t held[32];
static bool caps_lock, extended;
static volatile bool interrupted;   /* Ctrl+C was pressed */

/* The second byte of each extended key we know, and the code we give it. */
static int extended_key(uint8_t key) {
    switch (key) {
    case 0x48: return KEY_UP;
    case 0x50: return KEY_DOWN;
    case 0x4B: return KEY_LEFT;
    case 0x4D: return KEY_RIGHT;
    case 0x47: return KEY_HOME;
    case 0x4F: return KEY_END;
    case 0x53: return KEY_DELETE;
    case 0x49: return KEY_PAGE_UP;
    case 0x51: return KEY_PAGE_DOWN;
    default:   return 0;
    }
}

/* A ring buffer: the interrupt handler adds characters at `head`,
   keyboard_getchar takes them from `tail`. */
#define BUFFER_SIZE 128
static uint8_t buffer[BUFFER_SIZE];
static volatile uint32_t head, tail;
static struct wait_queue waiting;  /* threads blocked in keyboard_getchar */
/* The interrupt runs on the BSP; keyboard_getchar may run on any CPU.
   Turning interrupts off only stops this CPU, so the buffer needs a lock. */
static struct lock keyboard_lock;

static void buffer_put(uint8_t c) {
    uint32_t next = (head + 1) % BUFFER_SIZE;
    if (next == tail) return;          /* full: drop the key rather than overwrite */
    buffer[head] = c;
    head = next;
}

/* Put a key in the buffer, and wake the thread waiting for one. */
static void key_typed(uint8_t c) {
    if (c == KEY_MENU || c == KEY_F2 || c == KEY_F5) return;    /* they mean nothing in the shell */
    if (c == CTRL('c')) interrupted = true;     /* one store: no lock needed */
    lock_acquire(&keyboard_lock);
    buffer_put(c);
    wait_queue_wake_all(&waiting);     /* the first to run takes it, the others wait on */
    lock_release(&keyboard_lock);
}

static keyboard_event_sink event_sink;      /* a program has the keyboard */

void keyboard_set_event_sink(keyboard_event_sink new_sink) {
    __atomic_store_n(&event_sink, new_sink, __ATOMIC_RELEASE);
}

/* The key that woke the machine is for nobody else, and neither are its repeats
   and its release. */
static bool wakes_machine(const struct key_event *e) {
    static volatile uint8_t waking;             /* its usage, while it is held */
    if (e->state == INPUT_PRESSED) {
        bool woke = suspend_input("a key was pressed");
        if (woke) waking = e->code;
        else if (e->code == waking) waking = 0;
        return woke;
    }
    if (e->state == INPUT_REPEATED && suspend_active()) return true;    /* held since before */
    if (e->code != waking || waking == 0) return false;
    if (e->state == INPUT_RELEASED) waking = 0;
    return true;
}

void keyboard_event(const struct key_event *e) {
    if (wakes_machine(e)) return;
    keyboard_event_sink to = __atomic_load_n(&event_sink, __ATOMIC_ACQUIRE);
    if (to) {
        to(e);
        return;
    }
    if (e->state == INPUT_RELEASED || e->key <= 0 || e->key > 255) return;
    key_typed((uint8_t)e->key);
}

uint8_t keyboard_modifiers(uint8_t usb_bits, bool caps) {
    return (uint8_t)((usb_bits & 0x11 ? INPUT_CTRL : 0) | (usb_bits & 0x22 ? INPUT_SHIFT : 0) |
                     (usb_bits & 0x44 ? INPUT_ALT : 0) | (usb_bits & 0x88 ? INPUT_WINDOWS : 0) |
                     (caps ? INPUT_CAPS : 0));
}

void keyboard_type_shell(int key) {
    if (key > 0 && key < 256) key_typed((uint8_t)key);
}

/* What a key types: a character, a KEY_ code, or 0. */
static int typed_by(uint8_t scan, bool after_e0, uint8_t usage, uint8_t modifiers) {
    if (usage == USAGE_LEFT_WINDOWS || usage == USAGE_RIGHT_WINDOWS) return KEY_MENU;
    if (usage == USAGE_F2) return KEY_F2;
    if (usage == USAGE_F5) return KEY_F5;
    if (after_e0) return extended_key(scan);
    if (scan >= sizeof(normal_map)) return 0;
    char c = modifiers & INPUT_SHIFT ? shift_map[scan] : normal_map[scan];
    /* Caps Lock flips the case of letters only. */
    if ((modifiers & INPUT_CAPS) && c >= 'a' && c <= 'z') c -= 32;
    else if ((modifiers & INPUT_CAPS) && c >= 'A' && c <= 'Z') c += 32;
    /* Ctrl + letter: the letter's control code. */
    if ((modifiers & INPUT_CTRL) && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c = CTRL(c);
    return (unsigned char)c;
}

static void keyboard_irq(void) {
    /* The mouse sends its bytes through the same port (step 53). Leave
       them for mouse_irq: bit 5 of the status says the byte is the mouse's. */
    uint8_t status = inb(0x64);
    if (!(status & 0x01) || (status & 0x20)) return;
    uint8_t code = inb(KEYBOARD_DATA);

    if (code == EXTENDED) { extended = true; return; }
    bool was_extended = extended, released = code & RELEASED;
    extended = false;
    uint8_t scan = code & ~RELEASED;
    uint8_t usage = was_extended ? (scan < sizeof(extended_usages) ? extended_usages[scan] : 0)
                                 : (scan < sizeof(usages) ? usages[scan] : 0);
    if (usage == 0) return;             /* no key we know */

    /* A key that is held sends its code again and again. */
    uint8_t bit = (uint8_t)(1 << (usage & 7));
    bool was_down = held[usage >> 3] & bit;
    if (released) held[usage >> 3] &= (uint8_t)~bit;
    else held[usage >> 3] |= bit;
    if (usage == CAPS_LOCK && !released && !was_down) caps_lock = !caps_lock;

    struct key_event e = {
        .code = usage,
        .state = released ? INPUT_RELEASED : was_down ? INPUT_REPEATED : INPUT_PRESSED,
        .modifiers = keyboard_modifiers(held[USAGE_LEFT_CTRL >> 3], caps_lock),
    };
    if (!released) e.key = typed_by(scan, was_extended, usage, e.modifiers);
    keyboard_event(&e);
}

bool keyboard_interrupted(void) {
    /* Read and clear in one atomic step, so a Ctrl+C typed in between is
       not lost. */
    return __atomic_exchange_n(&interrupted, false, __ATOMIC_ACQ_REL);
}

static bool present;

bool keyboard_present(void) {
    return present;
}

/* The controller's commands, and bits of its configuration (mouse.c has more). */
#define KEYBOARD_COMMAND   0x64
#define CMD_READ_CONFIG    0x20
#define CMD_WRITE_CONFIG   0x60
#define CMD_ENABLE_PORT    0xAE
#define CONFIG_IRQ         0x01     /* raise IRQ 1 for a byte                      */
#define CONFIG_CLOCK_OFF   0x10
#define CONFIG_TRANSLATE   0x40     /* scan code set 2, which keyboards send, to 1 */
#define KEYBOARD_ENABLE    0xF4     /* to the keyboard: send keys                  */

/* Wait, not for ever, until a bit of the status register is as wanted. */
static bool wait_status(uint8_t bit, bool set) {
    for (int i = 0; i < 100000; i++) {
        if (!!(inb(KEYBOARD_COMMAND) & bit) == set) return true;
    }
    return false;
}

static void drain(void) {
    for (int i = 0; i < 64 && (inb(KEYBOARD_COMMAND) & 1); i++) inb(KEYBOARD_DATA);
}

/* A BIOS leaves the keyboard ready for use with IRQ 1. UEFI firmware asks it
   itself, and may leave the interrupt and the translation off. Interrupts are
   off, so the answers are not taken by keyboard_irq or mouse_irq. */
static void controller_setup(void) {
    drain();
    wait_status(2, false);
    outb(KEYBOARD_COMMAND, CMD_READ_CONFIG);
    uint8_t status, config;
    do {
        if (!wait_status(1, true)) return;
        status = inb(KEYBOARD_COMMAND);
        config = inb(KEYBOARD_DATA);
    } while (status & 0x20);                    /* the mouse's: it is on already */
    config = (config | CONFIG_IRQ | CONFIG_TRANSLATE) & ~CONFIG_CLOCK_OFF;
    wait_status(2, false);
    outb(KEYBOARD_COMMAND, CMD_WRITE_CONFIG);
    wait_status(2, false);
    outb(KEYBOARD_DATA, config);
    wait_status(2, false);
    outb(KEYBOARD_COMMAND, CMD_ENABLE_PORT);
    wait_status(2, false);
    outb(KEYBOARD_DATA, KEYBOARD_ENABLE);
    wait_status(1, true);                       /* its "got it" */
    drain();
}

void keyboard_init(void) {
    present = inb(KEYBOARD_COMMAND) != 0xFF;    /* what nothing answers */
    if (!present) return;
    uint64_t flags = interrupts_off();
    controller_setup();
    interrupts_restore(flags);
    irq_register(1, keyboard_irq);              /* IRQ 1 is the keyboard */
}

int keyboard_getchar(void) {
    lock_acquire(&keyboard_lock);
    while (head == tail) {
        wait_queue_add(&waiting, thread_current());
        /* We cannot block while holding the lock (the interrupt needs it to
           wake us). A key that arrives between this release and the block
           is not lost: thread_unblock leaves a note, and thread_block
           returns at once. */
        lock_release(&keyboard_lock);
        thread_block();             /* the keyboard interrupt will wake us */
        lock_acquire(&keyboard_lock);
        wait_queue_remove(&waiting, thread_current());
    }
    int c = buffer[tail];
    tail = (tail + 1) % BUFFER_SIZE;
    lock_release(&keyboard_lock);
    return c;
}

bool keyboard_has_key(void) {
    return __atomic_load_n(&head, __ATOMIC_ACQUIRE) != __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
}

int keyboard_poll(void) {
    lock_acquire(&keyboard_lock);
    int c = -1;
    if (head != tail) {
        c = buffer[tail];
        tail = (tail + 1) % BUFFER_SIZE;
    }
    lock_release(&keyboard_lock);
    return c;
}
