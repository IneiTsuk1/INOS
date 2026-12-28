/* /dev/audio (sound.h): a WAV file that is written there plays. It is one stream
   of sound.c for whoever writes: programs that want one of their own open it
   with audio_open. What a program wrote plays to its end, also after the program
   has gone. */
#include <stddef.h>
#include "sound.h"
#include "mutex.h"
#include "print.h"
#include "string.h"
#include "inos/abi.h"
#include "inos/errno.h"

#define HEADER_MAX 512          /* a WAV header longer than this is refused */

static struct mutex lock;       /* everything below */
static enum { WANT_HEADER, PLAYING, BAD } state = BAD;
static struct sound_stream *stream;
static uint8_t header[HEADER_MAX];
static uint32_t header_length;
static uint32_t rate, channels;
static uint8_t carry[4];        /* part of a frame from the last write */
static uint32_t carry_length;
static uint64_t files, total_bytes;                 /* for `sound` */
static uint32_t last_rate, last_channels;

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

/* False if the card failed, or the program was told to end. */
static bool put(const uint8_t *data, uint64_t length) {
    while (length > 0) {
        int64_t n = sound_play(stream, data, length, false);
        if (n <= 0) return false;
        data += n;
        length -= (uint64_t)n;
    }
    return true;
}

static bool play(const uint8_t *data, uint64_t length) {
    uint32_t in_frame = channels * 2;
    total_bytes += length;
    if (carry_length > 0) {                           /* finish the frame from last time */
        while (carry_length < in_frame && length > 0) {
            carry[carry_length++] = *data++;
            length--;
        }
        if (carry_length < in_frame) return true;
        carry_length = 0;
        if (!put(carry, in_frame)) return false;
    }
    uint64_t whole = length - length % in_frame;
    if (!put(data, whole)) return false;
    memcpy(carry, data + whole, length - whole);
    carry_length = (uint32_t)(length - whole);
    return true;
}

/* A new file: after the old one, so that `play a; play b` plays both. */
static bool begin(void) {
    if (stream) {
        if (sound_control(stream, AUDIO_DRAIN, 0, false) == -EINTR) return false;
        sound_close(stream);
        stream = NULL;
    }
    state = WANT_HEADER;
    header_length = 0;
    carry_length = 0;
    return true;
}

static int64_t take(uint64_t offset, const uint8_t *data, uint64_t length) {
    if (offset == 0 && !begin()) return -1;
    uint64_t taken = length;
    if (state == WANT_HEADER) {
        uint64_t n = HEADER_MAX - header_length < length ? HEADER_MAX - header_length : length;
        memcpy(header + header_length, data, n);
        uint32_t before = header_length;
        header_length += (uint32_t)n;
        int64_t end = parse_header();
        if (end == 0) return (int64_t)taken;          /* all of it was header */
        state = BAD;
        if (end < 0 || sound_open(false, rate, channels, &stream) != 0) return -1;
        state = PLAYING;
        files++;
        last_rate = rate;
        last_channels = channels;
        /* The samples start inside what was just copied. */
        uint64_t skip = (uint64_t)end - before;
        data += skip;
        length -= skip;
    }
    if (state == PLAYING && !play(data, length)) state = BAD;
    return state == BAD ? -1 : (int64_t)taken;
}

int64_t sound_write(uint64_t offset, const void *data, uint64_t length) {
    if (!sound_present()) return -1;
    mutex_lock(&lock);
    int64_t result = take(offset, data, length);
    mutex_unlock(&lock);
    return result;
}

void sound_wav_list(void) {
    mutex_lock(&lock);
    kprintf("/dev/audio: %lu WAV files, %lu bytes written", files, total_bytes);
    if (files) kprintf("; the last: %u Hz, %u channel%s", last_rate, last_channels, last_channels == 1 ? "" : "s");
    kprintf("\n");
    mutex_unlock(&lock);
}
