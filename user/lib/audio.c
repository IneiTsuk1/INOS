/* See audio.h. */
#include "audio.h"
#include "libc.h"
#include "sys/syscall.h"

#define VOLUME     "/dev/volume"
#define WAV_HEADER 44                       /* of the files that we make */

int audio_open(int direction, unsigned rate, unsigned channels) {
    struct audio_format format = { .size = sizeof(format), .direction = (uint32_t)direction, .rate = rate,
                                   .channels = channels };
    return (int)__syscall_ret(__syscall1(SYS_AUDIO_OPEN, &format));
}

static int64_t control(int stream, int command, int64_t value) {
    return __syscall_ret(__syscall3(SYS_AUDIO_CONTROL, stream, command, value));
}

static int write_all(int fd, const void *data, size_t bytes) {
    for (const char *from = data; bytes > 0; ) {
        ssize_t n = write(fd, from, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        from += n;
        bytes -= (size_t)n;
    }
    return 0;
}

int audio_play(int stream, const void *samples, size_t bytes) {
    return write_all(stream, samples, bytes);
}

int audio_finish(int stream) {
    int64_t result;
    do result = control(stream, AUDIO_DRAIN, 0); while (result < 0 && errno == EINTR);
    int error = errno;
    close(stream);
    errno = error;
    return (int)result;
}

int audio_drop(int stream)               { return (int)control(stream, AUDIO_DROP, 0); }
int audio_pause(int stream, bool paused) { return (int)control(stream, AUDIO_PAUSE, paused); }
int audio_volume(int stream, int volume) { return (int)control(stream, AUDIO_VOLUME, volume); }
int64_t audio_queued(int stream)         { return control(stream, AUDIO_QUEUED, 0); }
int64_t audio_lost(int stream)           { return control(stream, AUDIO_LOST, 0); }

int volume_get(void) {
    char text[8] = "";
    int fd = open(VOLUME, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    return n > 0 ? atoi(text) : -1;
}

void volume_set(int volume) {
    char text[8];
    int n = snprintf(text, sizeof(text), "%d\n", volume < 0 ? 0 : volume > 100 ? 100 : volume);
    int fd = open(VOLUME, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    write(fd, text, (size_t)n);
    close(fd);
}

/* ---- WAV files ---- */

static uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }

static void put16(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, v);
    put16(p + 2, v >> 16);
}

static bool read_exactly(int fd, void *to, size_t bytes) {
    size_t done = 0;
    while (done < bytes) {
        ssize_t n = read(fd, (char *)to + done, bytes - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

/* RIFF, its size, WAVE, and then chunks: a name, a size, and so many bytes, with
   one more if that is odd. "fmt " comes before "data". errno, or 0. */
static int read_header(struct wav *w) {
    uint8_t head[12], format[16];
    bool known = false;
    if (!read_exactly(w->fd, head, 12) || memcmp(head, "RIFF", 4) != 0 || memcmp(head + 8, "WAVE", 4) != 0) return EINVAL;
    while (read_exactly(w->fd, head, 8)) {
        uint32_t size = get32(head + 4);
        off_t skip = (off_t)size + (size & 1);
        if (memcmp(head, "data", 4) == 0) {
            if (!known) return EINVAL;
            w->length = w->left = size;
            return 0;
        }
        if (memcmp(head, "fmt ", 4) == 0 && size >= sizeof(format)) {
            if (!read_exactly(w->fd, format, sizeof(format))) return EINVAL;
            w->channels = get16(format + 2);
            w->rate = get32(format + 4);
            if (get16(format) != 1 || get16(format + 14) != 16 || w->channels < 1 || w->channels > 2 || w->rate == 0) return ENOTSUP;
            known = true;
            skip -= sizeof(format);
        }
        if (lseek(w->fd, skip, SEEK_CUR) < 0) return errno;
    }
    return EINVAL;                              /* no samples in it */
}

int wav_open(struct wav *w, const char *path) {
    *w = (struct wav){ .fd = open(path, O_RDONLY | O_CLOEXEC) };
    if (w->fd < 0) return -1;
    int error = read_header(w);
    if (error == 0) return 0;
    close(w->fd);
    w->fd = -1;
    errno = error;
    return -1;
}

ssize_t wav_read(struct wav *w, void *samples, size_t bytes) {
    if (bytes > w->left) bytes = (size_t)w->left;
    if (bytes == 0) return 0;
    ssize_t n = read(w->fd, samples, bytes);
    if (n > 0) w->left -= (uint64_t)n;
    return n;
}

static int write_header(struct wav *w) {
    uint8_t h[WAV_HEADER];
    uint32_t frame = w->channels * 2;
    memcpy(h, "RIFF....WAVEfmt ", 16);
    put32(h + 4, (uint32_t)w->length + WAV_HEADER - 8);
    put32(h + 16, 16);
    put16(h + 20, 1);                           /* PCM */
    put16(h + 22, w->channels);
    put32(h + 24, w->rate);
    put32(h + 28, w->rate * frame);
    put16(h + 32, frame);
    put16(h + 34, 16);
    memcpy(h + 36, "data", 4);
    put32(h + 40, (uint32_t)w->length);
    return write_all(w->fd, h, sizeof(h));
}

int wav_create(struct wav *w, const char *path, unsigned rate, unsigned channels) {
    *w = (struct wav){ .fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666), .rate = rate,
                       .channels = channels, .made = true };
    if (w->fd < 0) return -1;
    if (write_header(w) == 0) return 0;         /* wav_close puts the right lengths in */
    int error = errno;
    close(w->fd);
    w->fd = -1;
    errno = error;
    return -1;
}

int wav_write(struct wav *w, const void *samples, size_t bytes) {
    if (w->length + bytes > UINT32_MAX - WAV_HEADER) {      /* its lengths have 32 bits */
        errno = EFBIG;
        return -1;
    }
    if (write_all(w->fd, samples, bytes) < 0) return -1;
    w->length += bytes;
    return 0;
}

int wav_close(struct wav *w) {
    int error = 0;
    if (w->made && (lseek(w->fd, 0, SEEK_SET) < 0 || write_header(w) < 0)) error = errno;
    if (close(w->fd) < 0 && error == 0) error = errno;
    w->fd = -1;
    if (error) errno = error;
    return error ? -1 : 0;
}
