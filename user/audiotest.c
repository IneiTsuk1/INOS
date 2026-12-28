/* audiotest: streams of sound (audio.h, docs/app-api.md): several at once, pausing,
   waiting, recording, permissions, and WAV files. Needs a sound card that plays
   and records (QEMU: hda-output and hda-micro). It plays tones of 1000 and 1540 Hz
   at once, which tests/check_audio.py looks for in what came out. */
#include "libc.h"
#include "audio.h"

#define PI   3.14159265358979323846
#define FILE_NAME "/tmp/audiotest.wav"

static int passed, failed;

static void check(bool ok, const char *what) {
    printf("  %s  %s\n", ok ? "ok    " : "FAILED", what);
    if (ok) passed++;
    else failed++;
}

static bool failed_with(int64_t result, int e) {
    return result < 0 && errno == e;
}

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static short *tone(double hz, unsigned rate, unsigned channels, size_t frames) {
    short *samples = malloc(frames * channels * sizeof(short));
    for (size_t i = 0; samples && i < frames * channels; i++) {
        samples[i] = (short)(8000 * sin(2 * PI * hz * (double)(i / channels) / rate));
    }
    return samples;
}

static void opening(void) {
    check(failed_with(audio_open(0, 48000, 2), EINVAL) && failed_with(audio_open(3, 48000, 2), EINVAL), "a direction that does not exist");
    check(failed_with(audio_open(AUDIO_PLAY, 3999, 2), EINVAL) && failed_with(audio_open(AUDIO_PLAY, 192001, 2), EINVAL), "too slow, too fast");
    check(failed_with(audio_open(AUDIO_PLAY, 48000, 0), EINVAL) && failed_with(audio_open(AUDIO_PLAY, 48000, 3), EINVAL), "no channel, three channels");
    int s[9], count = 0;
    while (count < 9 && (s[count] = audio_open(AUDIO_PLAY, 48000, 2)) >= 0) count++;
    check(count == 8 && errno == EMFILE, "eight streams and no more");
    short some[4] = { 0 };
    check(failed_with(read(s[0], some, sizeof(some)), EBADF), "one that plays gives nothing");
    check(failed_with(write(s[0], some, 3), EINVAL), "less than a frame");
    check(failed_with(audio_volume(s[0], 101), EINVAL) && failed_with(audio_volume(s[0], -1), EINVAL) && audio_volume(s[0], 0) == 0, "its volume is 0 to 100");
    check(failed_with(audio_volume(1, 50), EINVAL) && failed_with(audio_volume(99, 50), EBADF), "only a stream has one");
    while (count > 0) close(s[--count]);
}

static void mixing(void) {
    const size_t a_frames = 22050 / 2, b_frames = 48000 / 2;        /* half a second */
    short *a = tone(1000, 22050, 1, a_frames), *b = tone(1540, 48000, 2, b_frames);
    int s = audio_open(AUDIO_PLAY, 22050, 1), t = audio_open(AUDIO_PLAY, 48000, 2);
    check(a && b && s >= 0 && t >= 0, "two streams of different kinds");
    audio_pause(s, true);                       /* so that both begin at once */
    int64_t start = now_ms();
    bool ok = audio_play(s, a, a_frames * 2) == 0;
    check(ok && audio_queued(s) == (int64_t)a_frames, "one takes sound while it is paused");
    audio_pause(s, false);
    check(audio_play(t, b, b_frames * 4) == 0, "and another plays");
    check(audio_finish(s) == 0 && audio_finish(t) == 0, "until both have ended");
    int64_t took = now_ms() - start;
    printf("          half a second took %lld ms\n", (long long)took);
    check(took >= 450 && took < 3000, "in the time that they last, and not one after the other");
    free(a);
    free(b);
}

static void waiting(void) {
    static const char silence[65536];
    int s = audio_open(AUDIO_PLAY, 48000, 2);
    audio_pause(s, true);
    fcntl(s, F_SETFL, O_NONBLOCK);
    struct pollfd p = { .fd = s, .events = POLLOUT };
    check(poll(&p, 1, 0) == 1 && p.revents == POLLOUT, "poll: there is room");
    int64_t all = 0;
    ssize_t n;
    while ((n = write(s, silence, sizeof(silence))) > 0) all += n;
    check(errno == EAGAIN && all == 65536, "a third of a second fits");
    check(poll(&p, 1, 0) == 0, "poll: no room now");
    check(failed_with(audio_finish(dup(s)), EINVAL), "what is paused cannot end");
    audio_pause(s, false);
    check(poll(&p, 1, 2000) == 1 && p.revents == POLLOUT, "poll waits for room");
    check(audio_drop(s) == 0 && audio_queued(s) < 8192, "forget the rest");
    fcntl(s, F_SETFL, 0);
    check(audio_finish(s) == 0, "and soon it is silent");

    s = audio_open(AUDIO_PLAY, 48000, 2);
    pid_t child = fork();
    if (child == 0) for (;;) write(s, silence, sizeof(silence));
    usleep(300000);
    int status;
    check(kill(child, SIGKILL) == 0 && waitpid(child, &status, 0) == child, "a program that waits for room can be ended");
    write(s, silence, 4096);
    usleep(1000000);
    write(s, silence, 4096);
    usleep(100000);
    check(audio_lost(s) > 0, "a stream knows that it ran dry");
    close(s);
}

static void recording(unsigned rate, unsigned channels) {
    static short samples[2 * 48000];
    char what[80];
    int s = audio_open(AUDIO_RECORD, rate, channels);
    snprintf(what, sizeof(what), "record at %u Hz, %u channel%s", rate, channels, channels == 1 ? "" : "s");
    check(s >= 0, what);
    if (s < 0) return;
    struct pollfd p = { .fd = s, .events = POLLIN };
    check(failed_with(write(s, samples, 4), EBADF), "it takes nothing");
    check(poll(&p, 1, 2000) == 1 && p.revents == POLLIN, "poll waits for sound");
    int64_t start = now_ms();
    size_t want = rate / 2 * channels * sizeof(short), got = 0;
    while (got < want) {
        ssize_t n = read(s, (char *)samples + got, want - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    int64_t took = now_ms() - start;
    printf("          half a second took %lld ms\n", (long long)took);
    check(got == want && took >= 350 && took < 2000, "half a second comes in about that time");
    check(audio_pause(s, true) == 0 && audio_drop(s) == 0 && audio_queued(s) == 0, "pause it");
    fcntl(s, F_SETFL, O_NONBLOCK);
    usleep(50000);
    check(failed_with(read(s, samples, 64), EAGAIN), "then nothing comes");
    check(failed_with(audio_volume(s, 50), EINVAL), "it has no volume");
    audio_pause(s, false);
    usleep(16384 * 1000000ull / rate + 300000);
    check(audio_lost(s) > 0 && audio_queued(s) == 16384, "what nobody reads is lost, the oldest first");
    close(s);
}

/* In a child: what it gives up, it gives up for good. */
static void permission(int gives_up, int cannot, int can, const char *what) {
    fflush(stdout);
    int status = -1;
    pid_t child = fork();
    if (child == 0) {
        deny(gives_up, 0);
        bool refused = failed_with(audio_open(cannot, 48000, 1), EACCES);
        _exit(refused && audio_open(can, 48000, 1) >= 0 ? 0 : 1);
    }
    check(waitpid(child, &status, 0) == child && status == 0, what);
}

static void files(void) {
    static const short some[] = { 1, -2, 300, -400, 32767, -32768 };
    short back[8];
    struct wav w;
    check(wav_create(&w, FILE_NAME, 11025, 2) == 0 && wav_write(&w, some, 8) == 0 && wav_write(&w, some + 4, 4) == 0 && wav_close(&w) == 0, "make a WAV file");
    check(wav_open(&w, FILE_NAME) == 0 && w.rate == 11025 && w.channels == 2 && w.length == sizeof(some), "it says what it is");
    check(wav_read(&w, back, sizeof(back)) == sizeof(some) && memcmp(back, some, sizeof(some)) == 0 && wav_read(&w, back, 2) == 0, "and has what was written");
    wav_close(&w);
    check(wav_open(&w, "/etc/passwd") < 0 && errno == EINVAL && wav_open(&w, "/tmp/none.wav") < 0 && errno == ENOENT, "other files are none");
    int fd = open(FILE_NAME, O_WRONLY);
    lseek(fd, 34, SEEK_SET);
    write(fd, "\x08", 1);
    close(fd);
    check(wav_open(&w, FILE_NAME) < 0 && errno == ENOTSUP, "8 bits: not that kind");
    char start[30];
    fd = open(FILE_NAME, O_RDWR);
    read(fd, start, sizeof(start));
    close(fd);
    fd = open(FILE_NAME, O_WRONLY | O_TRUNC);
    write(fd, start, sizeof(start));
    close(fd);
    check(wav_open(&w, FILE_NAME) < 0 && errno == EINVAL, "cut short: refused");
    unlink(FILE_NAME);
}

int main(void) {
    printf("Opening:\n");
    opening();
    printf("Mixing:\n");
    mixing();
    printf("Waiting:\n");
    waiting();
    printf("Recording:\n");
    recording(48000, 2);
    recording(8000, 1);
    printf("Permissions:\n");
    permission(DENY_SOUND, AUDIO_PLAY, AUDIO_RECORD, "without \"sound\" it can only record");
    permission(DENY_MICROPHONE, AUDIO_RECORD, AUDIO_PLAY, "without \"microphone\" it can only play");
    printf("Files:\n");
    files();
    printf("audiotest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
