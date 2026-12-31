/* play FILE.wav: play a WAV file (docs/app-api.md): 16-bit PCM, mono or stereo.
   Several can play at once. */
#include "libc.h"
#include "audio.h"

static int complain(const char *what) {
    fprintf(stderr, "play: %s: %s\n", what, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    static char samples[8192];
    struct wav w;
    if (argc != 2) {
        fprintf(stderr, "Usage: play FILE.wav\n");
        return 2;
    }
    if (wav_open(&w, argv[1]) < 0) {
        if (errno == EINVAL) printf("play: %s is not a WAV file\n", argv[1]);
        else if (errno == ENOTSUP) printf("play: %s: only 16-bit PCM, 1 or 2 channels\n", argv[1]);
        else return complain(argv[1]);
        return 1;
    }
    unsigned long frames = w.length / (w.channels * 2);
    printf("%s: %u Hz, %s, %lu.%02lu s\n", argv[1], w.rate, w.channels == 1 ? "mono" : "stereo", frames / w.rate,
           frames % w.rate * 100 / w.rate);

    int stream = audio_open(AUDIO_PLAY, w.rate, w.channels);
    if (stream < 0) {
        fprintf(stderr, "play: %s\n", errno == ENODEV ? "there is no sound card" : strerror(errno));
        return 1;
    }
    ssize_t n;
    while ((n = wav_read(&w, samples, sizeof(samples))) > 0) {
        if (audio_play(stream, samples, (size_t)n) < 0) return complain("the sound card");
    }
    if (n < 0) return complain(argv[1]);
    wav_close(&w);
    return audio_finish(stream) < 0 ? complain("the sound card") : 0;
}
