/* record [-r RATE] [-s] SECONDS FILE.wav: record what the microphone hears, at
   44100 Hz and in mono, unless told another rate, or stereo with -s. Ctrl+C ends it
   early, and what was recorded by then is kept. (docs/app-api.md) */
#include "libc.h"
#include "audio.h"

static volatile sig_atomic_t stop;

static void on_interrupt(int sig) {
    (void)sig;
    stop = 1;
}

static int complain(const char *what) {
    fprintf(stderr, "record: %s: %s\n", what, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    static char samples[8192];
    unsigned rate = 44100, channels = 1;
    int option;
    while ((option = getopt(argc, argv, "r:s")) != -1) {
        if (option == 'r') rate = (unsigned)atoi(optarg);
        else if (option == 's') channels = 2;
        else argc = 0;
    }
    char *end = NULL;
    double seconds = argc - optind == 2 ? strtod(argv[optind], &end) : 0;
    if (!(seconds > 0 && seconds <= 86400) || *end != '\0') {
        fprintf(stderr, "Usage: record [-r RATE] [-s] SECONDS FILE.wav\n");
        return 2;
    }
    const char *file = argv[optind + 1];
    sigaction(SIGINT, &(struct sigaction){ .sa_handler = on_interrupt }, NULL);     /* it ends a read, too */

    int stream = audio_open(AUDIO_RECORD, rate, channels);
    if (stream < 0) {
        fprintf(stderr, "record: %s\n", errno == ENODEV ? "there is no microphone" : errno == EINVAL ?
                "it cannot be done at that rate (4000 to 192000)" : strerror(errno));
        return 1;
    }
    struct wav w;
    if (wav_create(&w, file, rate, channels) < 0) return complain(file);
    uint64_t want = (uint64_t)(seconds * rate) * channels * 2;
    int result = 0;
    while (!stop && result == 0 && w.length < want) {
        size_t most = want - w.length < sizeof(samples) ? (size_t)(want - w.length) : sizeof(samples);
        ssize_t n = read(stream, samples, most);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) result = complain("the sound card");
        else if (wav_write(&w, samples, (size_t)n) < 0) result = complain(file);
    }
    int64_t lost = audio_lost(stream);
    if (lost > 0) fprintf(stderr, "record: %lld frames were lost\n", (long long)lost);
    if (wav_close(&w) < 0) result = complain(file);
    if (result == 0) printf("%s: %.2f s\n", file, (double)w.length / (rate * channels * 2));
    return result;
}
