#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "keyboard.h"
#include "io.h"
#include "irq.h"
#include "thread.h"
#include "lock.h"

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

#define LEFT_SHIFT  0x2A
#define RIGHT_SHIFT 0x36
#define CONTROL     0x1D   /* left Ctrl; right Ctrl is 0xE0 then 0x1D */
#define LEFT_WINDOWS  0x5B          /* these two after an E0 byte */
#define RIGHT_WINDOWS 0x5C
#define CAPS_LOCK   0x3A
#define RELEASED    0x80   /* bit 7 set: the key was let go */
#define EXTENDED    0xE0   /* prefix for extra keys such as the arrows */

static bool shift_held, ctrl_held, windows_held, caps_lock, extended;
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
static struct thread *waiting;     /* a thread blocked in keyboard_getchar */
/* The interrupt runs on the BSP; keyboard_getchar may run on any CPU.
   Turning interrupts off only stops this CPU, so the buffer needs a lock. */
static struct lock keyboard_lock;

static void buffer_put(uint8_t c) {
    uint32_t next = (head + 1) % BUFFER_SIZE;
    if (next == tail) return;          /* full: drop the key rather than overwrite */
    buffer[head] = c;
    head = next;
}

static keyboard_sink sink;          /* step 55: the desktop can take keys */

void keyboard_set_sink(keyboard_sink new_sink) {
    sink = new_sink;
}

/* Put a key in the buffer, and wake the thread waiting for one. With
   `to_desktop`, the desktop may take it for a window instead. */
static void key_to(uint8_t c, bool to_desktop) {
    if (to_desktop && sink && sink(c)) return;  /* the desktop took it for a window */
    if (c == KEY_MENU) return;                  /* no desktop: it means nothing */
    if (c == CTRL('c')) interrupted = true;     /* one store: no lock needed */
    lock_acquire(&keyboard_lock);
    buffer_put(c);
    if (waiting) {
        thread_unblock(waiting);
        waiting = NULL;
    }
    lock_release(&keyboard_lock);
}

static void key_typed(uint8_t c) {
    key_to(c, true);
}

void keyboard_type(int key) {
    if (key > 0 && key < 256) key_typed((uint8_t)key);
}

void keyboard_type_shell(int key) {
    if (key > 0 && key < 256) key_to((uint8_t)key, false);
}

static void keyboard_irq(void) {
    /* The mouse sends its bytes through the same port (step 53). Leave
       them for mouse_irq: bit 5 of the status says the byte is the mouse's. */
    uint8_t status = inb(0x64);
    if (!(status & 0x01) || (status & 0x20)) return;
    uint8_t code = inb(KEYBOARD_DATA);

    if (code == EXTENDED) { extended = true; return; }

    bool released = code & RELEASED;
    uint8_t key = code & ~RELEASED;

    if (extended) {                     /* the second byte of an extended key */
        extended = false;
        if (key == CONTROL) { ctrl_held = !released; return; }   /* right Ctrl */
        if (key == LEFT_WINDOWS || key == RIGHT_WINDOWS) {
            /* Once a press: held down, the keyboard repeats it. */
            if (!released && !windows_held) key_typed(KEY_MENU);
            windows_held = !released;
            return;
        }
        int special = extended_key(key);
        if (special && !released) key_typed(special);
        return;
    }
    if (key == LEFT_SHIFT || key == RIGHT_SHIFT) { shift_held = !released; return; }
    if (key == CONTROL) { ctrl_held = !released; return; }
    if (released) return;
    if (key == CAPS_LOCK) { caps_lock = !caps_lock; return; }
    if (key >= sizeof(normal_map)) return;

    char c = shift_held ? shift_map[key] : normal_map[key];
    /* Caps Lock flips the case of letters only. */
    if (caps_lock && c >= 'a' && c <= 'z') c -= 32;
    else if (caps_lock && c >= 'A' && c <= 'Z') c += 32;
    /* Ctrl + letter: the letter's control code. */
    if (ctrl_held && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) c = CTRL(c);
    if (c) key_typed(c);
}

bool keyboard_interrupted(void) {
    /* Read and clear in one atomic step, so a Ctrl+C typed in between is
       not lost. */
    return __atomic_exchange_n(&interrupted, false, __ATOMIC_ACQ_REL);
}

void keyboard_init(void) {
    while (inb(0x64) & 1) inb(KEYBOARD_DATA);   /* throw away any old bytes */
    irq_register(1, keyboard_irq);              /* IRQ 1 is the keyboard */
}

int keyboard_getchar(void) {
    lock_acquire(&keyboard_lock);
    while (head == tail) {
        waiting = thread_current();
        /* We cannot block while holding the lock (the interrupt needs it to
           wake us). A key that arrives between this release and the block
           is not lost: thread_unblock leaves a note, and thread_block
           returns at once. */
        lock_release(&keyboard_lock);
        thread_block();             /* the keyboard interrupt will wake us */
        lock_acquire(&keyboard_lock);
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
