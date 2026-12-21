/* play FILE.wav: play a WAV file on the sound card (item 53). It checks
   the header, says what it is, and copies the file to /dev/audio, which
   plays it as it arrives. 16-bit PCM, mono or stereo, at the rates the
   card can make (8 to 96 kHz on Intel HDA). */
#include "libc.h"

static unsigned char buffer[8192];

static uint32_t le16(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const unsigned char *p) { return le16(p) | le16(p + 2) << 16; }

int main(void) {
    char name[128];
    if (args(name, sizeof(name)) <= 0) {
        print_error("usage: play FILE.wav\n");
        return 2;
    }
    int file = open(name, O_RDONLY);
    if (file < 0) {
        printf("play: cannot open %s\n", name);
        return 1;
    }
    /* The header: RIFF, WAVE, then chunks; we need "fmt " and "data". */
    int64_t got = read(file, buffer, 512);
    if (got < 12 || memcmp(buffer, "RIFF", 4) != 0 || memcmp(buffer + 8, "WAVE", 4) != 0) {
        printf("play: %s is not a WAV file\n", name);
        return 1;
    }
    uint32_t rate = 0, channels = 0, bits = 0, kind = 0, data_bytes = 0;
    for (int64_t at = 12; at + 8 <= got;) {
        uint32_t size = le32(buffer + at + 4);
        if (memcmp(buffer + at, "fmt ", 4) == 0 && at + 24 <= got) {
            kind = le16(buffer + at + 8);
            channels = le16(buffer + at + 10);
            rate = le32(buffer + at + 12);
            bits = le16(buffer + at + 22);
        }
        if (memcmp(buffer + at, "data", 4) == 0) {
            data_bytes = size;
            break;
        }
        at += 8 + size + (size & 1);
    }
    if (kind != 1 || bits != 16 || (channels != 1 && channels != 2) || rate == 0 || data_bytes == 0) {
        printf("play: %s: only 16-bit PCM, 1 or 2 channels\n", name);
        return 1;
    }
    uint32_t frames = data_bytes / (channels * 2);
    printf("%s: %u Hz, %s, %u.%02u s\n", name, rate, channels == 1 ? "mono" : "stereo",
           frames / rate, frames % rate * 100 / rate);

    int audio = open("/dev/audio", O_WRONLY);
    if (audio < 0) {
        print_error("play: no /dev/audio (no sound card?)\n");
        return 1;
    }
    /* Send what we read so far (the header too: /dev/audio reads it),
       then the rest. Writes wait while the card's ring is full. */
    int64_t sent = 0;
    for (int64_t n = got; n > 0; n = read(file, buffer, sizeof(buffer))) {
        if (write(audio, buffer, (size_t)n) != n) {
            print_error("play: the sound card refused the file\n");
            return 1;
        }
        sent += n;
    }
    close(audio);
    close(file);
    printf("play: sent %lld bytes\n", (long long)sent);
    return 0;
}
