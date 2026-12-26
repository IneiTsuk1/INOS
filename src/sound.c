#include <stddef.h>
#include "sound.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"

/* The ring is played round and round. Byte counts below go up forever;
   a count modulo the ring's size is a place in the ring.
     played   how far the hardware has got (from its position, checked
              every few milliseconds)
     written  how far we have filled
   We write only between played and played + ring size, and clear what
   was played, so when the samples run out the hardware plays silence
   until we stop it. */

#define HEADER_MAX   512        /* a WAV header longer than this is refused */
#define CHECK_MS     10         /* how often the sound thread looks         */
#define GAP          1024       /* bytes kept free in front of the hardware */
#define START_AFTER  16384      /* fill this much before starting           */

static const struct sound_driver *driver;
static struct mutex lock;       /* everything below */

static volatile bool lost;      /* the card was cut off */
static bool running;
static uint32_t last_position;
static uint64_t played, written;
static uint64_t idle_since;     /* TSC when played caught up with written */

/* The WAV file being written. */
static enum { WANT_HEADER, PLAYING, BAD } state = BAD;
static uint8_t header[HEADER_MAX];
static uint32_t header_length;
static uint32_t rate, channels;
static uint8_t carry[4];        /* part of a sample frame from the last write */
static uint32_t carry_length;

static uint32_t volume = 100;   /* 0 to 100; read without the lock */

/* For `sound`. */
static uint64_t files, total_bytes, underruns;
static uint32_t last_rate, last_channels;

void sound_register(const struct sound_driver *d) {
    if (driver == NULL) driver = d;
}

bool sound_present(void) {
    return driver != NULL && !lost;
}

/* Clear ring bytes [from, from + length), wrapping round. */
static void clear(uint64_t from, uint64_t length) {
    uint32_t size = driver->ring_size;
    while (length > 0) {
        uint32_t at = (uint32_t)(from % size);
        uint32_t n = size - at < length ? size - at : (uint32_t)length;
        memset(driver->ring + at, 0, n);
        from += n;
        length -= n;
    }
}

/* Catch up with the hardware: count what it played, and clear it. */
static void update(void) {
    if (!running) return;
    uint32_t position = driver->position();
    uint32_t moved = (position + driver->ring_size - last_position) % driver->ring_size;
    if (moved == 0) return;
    clear(played, moved);
    played += moved;
    last_position = position;
}

static void stop(void) {
    if (running) driver->stop();
    running = false;
    clear(0, driver->ring_size);
    played = written = 0;
    last_position = 0;
}

static void start(void) {
    if (running || written == 0) return;
    if (lost || !driver->start(rate)) {
        state = BAD;
        return;
    }
    running = true;
    last_position = 0;
    idle_since = 0;
}

void sound_lost(void *unused) {
    (void)unused;
    mutex_lock(&lock);
    lost = true;
    stop();
    mutex_unlock(&lock);
    kprintf_error("Sound: going on without a sound card\n");
}

/* Wait (with the lock dropped) until what is in the ring has played, so
   a new file follows the last one instead of cutting it off: `play a;
   play b` plays both. A stream that does not move for 2 s is given up. */
static void drain(void) {
    uint64_t last = played;
    int still = 0;
    while (written > 0 && state == PLAYING && (!running || played < written) && still < 2000 / CHECK_MS) {
        mutex_unlock(&lock);
        thread_sleep(CHECK_MS);
        mutex_lock(&lock);
        update();
        still = played == last ? still + 1 : 0;
        last = played;
    }
}

/* The sound thread: keeps `played` current while nobody writes, starts
   a sound shorter than START_AFTER, and stops the stream once everything
   written has played and a little silence after it. */
static void sound_thread(void *arg) {
    (void)arg;
    for (;;) {
        thread_sleep(CHECK_MS);
        mutex_lock(&lock);
        update();
        if (!running && written > 0 && state == PLAYING) start();   /* a short sound, or the end of one */
        if (running && played >= written) {
            if (idle_since == 0) idle_since = tsc_now();
            else if (tsc_now() - idle_since > tsc_per_ms * 100) stop();
        } else {
            idle_since = 0;
        }
        mutex_unlock(&lock);
    }
}

static uint32_t read16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t read32(const uint8_t *p) { return read16(p) | read16(p + 2) << 16; }

/* Look through the header so far. Returns how many of its bytes are the
   header (the samples start after), 0 if more is needed, -1 if it is not
   a WAV file we can play. */
static int64_t parse_header(void) {
    if (header_length < 12) return 0;
    if (memcmp(header, "RIFF", 4) != 0 || memcmp(header + 8, "WAVE", 4) != 0) return -1;
    bool have_format = false;
    uint32_t at = 12;
    while (at + 8 <= header_length) {
        uint32_t size = read32(header + at + 4);
        if (memcmp(header + at, "data", 4) == 0) {
            return have_format ? (int64_t)(at + 8) : -1;
        }
        if (memcmp(header + at, "fmt ", 4) == 0) {
            if (at + 8 + 16 > header_length) return 0;
            const uint8_t *f = header + at + 8;
            uint32_t kind = read16(f), bits = read16(f + 14);
            channels = read16(f + 2);
            rate = read32(f + 4);
            if (kind != 1 || bits != 16 || (channels != 1 && channels != 2) || rate == 0) return -1;
            have_format = true;
        }
        if (size > HEADER_MAX) return -1;
        at += 8 + size + (size & 1);              /* chunks are padded to even sizes */
    }
    return header_length >= HEADER_MAX ? -1 : 0;
}

/* Put whole frames into the ring as 16-bit stereo, waiting for room. */
static void put_frames(const uint8_t *data, uint64_t frames) {
    uint32_t size = driver->ring_size;
    uint32_t in_frame = channels * 2;
    while (frames > 0) {
        update();
        if (running && written < played + GAP) {     /* we fell behind: skip ahead */
            underruns++;
            written = (played + GAP + 3) & ~3ull;
        }
        uint64_t room = played + size - GAP - written;
        if (running && room < 4) {
            mutex_unlock(&lock);
            thread_sleep(CHECK_MS / 2);
            mutex_lock(&lock);
            continue;
        }
        if (!running && written + 4 > size - GAP) {  /* full before the start */
            start();
            if (!running) return;
            continue;
        }
        if (!running) room = size - GAP - written;
        uint64_t n = room / 4 < frames ? room / 4 : frames;
        /* An ear hears half of the volume as half as loud when it is squared. */
        uint32_t set = __atomic_load_n(&volume, __ATOMIC_RELAXED);
        int32_t gain = (int32_t)(set * set);         /* of 10000 */
        for (uint64_t i = 0; i < n; i++) {
            int16_t *to = (int16_t *)(driver->ring + written % size);
            int16_t left, right;
            memcpy(&left, data, 2);
            memcpy(&right, data + (channels == 2 ? 2 : 0), 2);
            to[0] = (int16_t)(left * gain / 10000);
            to[1] = (int16_t)(right * gain / 10000);
            data += in_frame;
            written += 4;
        }
        frames -= n;
        if (!running && written >= START_AFTER) start();
    }
}

static void play(const uint8_t *data, uint64_t length) {
    uint32_t in_frame = channels * 2;
    total_bytes += length;
    if (carry_length > 0) {                           /* finish the frame from last time */
        while (carry_length < in_frame && length > 0) {
            carry[carry_length++] = *data++;
            length--;
        }
        if (carry_length < in_frame) return;
        put_frames(carry, 1);
        carry_length = 0;
    }
    uint64_t frames = length / in_frame;
    put_frames(data, frames);
    data += frames * in_frame;
    length -= frames * in_frame;
    memcpy(carry, data, length);
    carry_length = (uint32_t)length;
}

int64_t sound_write(uint64_t offset, const void *buffer, uint64_t length) {
    if (!sound_present()) return -1;
    const uint8_t *data = buffer;
    mutex_lock(&lock);
    if (offset == 0) {                                /* a new file: after the old one */
        drain();
        stop();
        state = WANT_HEADER;
        header_length = 0;
        carry_length = 0;
    }
    uint64_t taken = length;
    if (state == WANT_HEADER) {
        uint64_t n = HEADER_MAX - header_length < length ? HEADER_MAX - header_length : length;
        memcpy(header + header_length, data, n);
        uint32_t before = header_length;
        header_length += (uint32_t)n;
        int64_t end = parse_header();
        if (end < 0) {
            state = BAD;
        } else if (end > 0) {
            state = PLAYING;
            files++;
            last_rate = rate;
            last_channels = channels;
            /* The samples start inside what was just copied. */
            uint64_t skip = (uint64_t)end - before;
            data += skip;
            length -= skip;
        } else {
            length = 0;                               /* all of it was header */
        }
    }
    if (state == BAD) {
        mutex_unlock(&lock);
        return -1;
    }
    if (state == PLAYING && length > 0) play(data, length);
    int64_t result = state == BAD ? -1 : (int64_t)taken;
    mutex_unlock(&lock);
    return result;
}

int64_t sound_volume_read(uint64_t offset, void *buffer, uint64_t length) {
    char text[5];
    uint32_t v = __atomic_load_n(&volume, __ATOMIC_RELAXED), n = 0;
    if (v >= 100) text[n++] = '1';
    if (v >= 10) text[n++] = (char)('0' + v / 10 % 10);
    text[n++] = (char)('0' + v % 10);
    text[n++] = '\n';
    if (offset >= n) return 0;
    if (length > n - offset) length = n - offset;
    memcpy(buffer, text + offset, length);
    return (int64_t)length;
}

int64_t sound_volume_write(uint64_t offset, const void *buffer, uint64_t length) {
    const char *text = buffer;
    uint32_t v = 0, digits = 0;
    (void)offset;                                /* echo 50 >> /dev/volume is fine too */
    while (digits < length && digits < 4 && text[digits] >= '0' && text[digits] <= '9') {
        v = v * 10 + (uint32_t)(text[digits++] - '0');
    }
    bool more = digits < length && !(digits + 1 == length && text[digits] == '\n');
    if (digits == 0 || more || v > 100) return -1;
    __atomic_store_n(&volume, v, __ATOMIC_RELAXED);
    return (int64_t)length;
}

void sound_list(void) {
    if (driver == NULL) {
        kprintf("No sound card.\n");
        return;
    }
    driver->list();
    mutex_lock(&lock);
    kprintf("Sound: %s; ring %u KiB; %lu WAV files, %lu bytes written, %lu underruns; volume %u\n",
            lost ? "cut off" : running ? "playing" : "idle", driver->ring_size / 1024, files, total_bytes, underruns, volume);
    if (files) kprintf("Last file: %u Hz, %u channel%s, 16 bits\n", last_rate, last_channels,
                       last_channels == 1 ? "" : "s");
    mutex_unlock(&lock);
}

/* Started by sound_init once a driver registered. */
void sound_init(void) {
    if (driver == NULL) return;
    thread_create("sound", sound_thread, NULL);
}
