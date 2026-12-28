#include <stddef.h>
#include "sound.h"
#include "devices.h"
#include "heap.h"
#include "lock.h"
#include "mix.h"
#include "poll.h"
#include "print.h"
#include "string.h"
#include "thread.h"
#include "tsc.h"
#include "inos/abi.h"
#include "inos/errno.h"

/* The card always runs at CARD_RATE, in 16-bit stereo. Frame counts below go up
   for as long as it runs; a count modulo a ring's size is a place in the ring.

     playing      ... silence | what is mixed already ... | silence ...
                              ^ out.passed                ^ each stream's own `card_at`

   Each stream that plays adds its samples to the card's ring from its card_at
   on, up to AHEAD of the hardware. So a stream that is late goes on right after
   its last sample, whatever the others did meanwhile. What was played is
   cleared: when nobody adds anything, the hardware plays silence.

   Recording is the other way round: each stream copies from the card's ring
   what came since its last look. */

#define CARD_RATE     48000
#define CHECK_MS      10            /* how often the thread looks while the card runs */
#define AHEAD         6144          /* mixed ahead of the hardware: 128 ms */
#define LEAST_AHEAD   1024          /* a stream begins so far ahead of it: 21 ms */
#define PART          512           /* frames mixed at once, with interrupts off */
#define IDLE_MS       100           /* silence before the card is stopped */
#define STUCK_MS      2000          /* a card that does not move so long has failed */
#define STREAM_FRAMES 16384         /* a stream's ring: 0.34 s at 48 kHz */
#define POLL_ROOM     1024          /* poll says that one can be written to from here on */
#define MAX_STREAMS   32
#define MAX_OF_ONE    8             /* one program's */

struct sound_stream {
    struct sound_stream *next;
    bool record;
    uint32_t channels;
    int owner;                      /* the process that opened it */
    struct frame_ring ring;         /* frames at its own rate */
    struct resampler rate;          /* playing: `at` is the next frame of ours to mix;
                                       recording: the next frame of the card's to take */
    uint64_t taken;                 /* recording: frames that were read ... */
    uint64_t end;                   /* ... of so many that came; playing: written */
    uint64_t card_at;               /* playing: where its next frame goes on the card */
    uint32_t volume;                /* 0 to 100 */
    bool paused;
    bool began;                     /* card_at counts */
    bool failed;                    /* the card did */
    uint64_t lost;                  /* playing: times it ran dry; recording: frames nobody read */
    struct wait_queue waiters;
};

/* One direction of the card. Only the sound thread writes here. */
struct side {
    const struct sound_ring *card;
    struct frame_ring ring;
    volatile bool running;
    uint32_t last;                  /* the position at the last look, in frames */
    uint64_t passed;                /* frames played or filled since the start */
    uint64_t moved_tsc;             /* when that last grew */
    uint64_t wanted_tsc;            /* when somebody last wanted it */
};

static const struct sound_driver *driver;
static struct thread *worker;
static struct lock lock;            /* the streams, and `passed` of both sides */
LOCK_STATS(sound, &lock, "sound");
static struct sound_stream *streams;
static struct side out, in;
static volatile bool lost;          /* the card was cut off */
static uint32_t volume = 100;       /* 0 to 100; read without the lock */
static uint64_t opened, frames_played, frames_recorded, ran_dry, failures;     /* for `sound` */

void sound_register(const struct sound_driver *d) {
    if (driver) return;
    driver = d;
    out.card = &d->play;
    in.card = &d->record;
    out.ring = (struct frame_ring){ (struct frame *)d->play.memory, d->play.size / sizeof(struct frame) };
    in.ring = (struct frame_ring){ (struct frame *)d->record.memory, d->record.size / sizeof(struct frame) };
}

static bool can(const struct side *side) {
    return driver != NULL && !lost && worker != NULL && side->card->memory != NULL;
}

bool sound_present(void)      { return can(&out); }
bool sound_can_record(void)   { return can(&in); }
const char *sound_name(void)  { return driver ? driver->name : NULL; }

/* ---- The card (the sound thread) ----------------------------------------------- */

/* Every stream on this side ends with an error. The lock is held. */
static void fail_streams(bool record) {
    for (struct sound_stream *s = streams; s; s = s->next) {
        if (s->record != record || s->failed) continue;
        s->failed = true;
        wait_queue_wake_all(&s->waiters);
    }
}

static void side_failed(struct side *side) {
    lock_acquire(&lock);
    fail_streams(side == &in);
    failures++;
    lock_release(&lock);
    poll_notify();
    if (!lost) kprintf_error("sound: the card does not %s\n", side == &in ? "record" : "play");
}

static void side_stop(struct side *side) {
    if (!side->running) return;
    side->card->stop();
    lock_acquire(&lock);
    side->running = false;
    for (struct sound_stream *s = streams; s; s = s->next) {
        if (s->record != (side == &in)) continue;
        if (!s->record && s->began && !s->paused && !s->failed) s->lost++, ran_dry++;   /* all played, and nobody waits for its end */
        s->began = false;
    }
    lock_release(&lock);
}

static void side_start(struct side *side) {
    mix_clear(&side->ring, 0, side->ring.size);
    side->last = 0;
    side->passed = 0;
    side->moved_tsc = side->wanted_tsc = tsc_now();
    if (lost || !side->card->start(CARD_RATE)) {
        side_failed(side);
        return;
    }
    side->running = true;
}

/* How far has the hardware got? False if it is stuck. */
static bool side_look(struct side *side) {
    uint32_t position = side->card->position() / (uint32_t)sizeof(struct frame) % side->ring.size;
    uint32_t moved = (position - side->last) & (side->ring.size - 1);
    uint64_t now = tsc_now();
    if (moved == 0) return now - side->moved_tsc < tsc_per_ms * STUCK_MS;
    if (side == &out) mix_clear(&side->ring, side->passed, moved);
    side->last = position;
    side->moved_tsc = now;
    lock_acquire(&lock);
    side->passed += moved;
    lock_release(&lock);
    if (side == &out) frames_played += moved;
    else frames_recorded += moved;
    return true;
}

/* Has it samples that the card does not have yet? */
static bool to_mix(const struct sound_stream *s) {
    return !s->record && !s->paused && !s->failed && s->rate.at < s->end;
}

/* Add up to PART frames of `s` to the card's ring. False if there is nothing
   more to do for now. The lock is held. */
static bool mix_part(struct sound_stream *s) {
    if (!to_mix(s)) return false;
    if (!s->began || s->card_at < out.passed + LEAST_AHEAD / 2) {
        /* New, or its samples came too late: the hardware is there already. */
        if (s->began) s->lost++, ran_dry++;
        s->card_at = out.passed + LEAST_AHEAD;
        s->began = true;
    }
    uint64_t limit = out.passed + AHEAD;
    if (s->card_at >= limit) return false;
    uint32_t most = limit - s->card_at < PART ? (uint32_t)(limit - s->card_at) : PART;
    uint32_t set = __atomic_load_n(&volume, __ATOMIC_RELAXED);
    uint32_t gain = (uint32_t)((uint64_t)mix_gain(set) * mix_gain(s->volume) / MIX_LOUDEST);
    s->card_at += mix_add(&s->rate, &s->ring, s->end, &out.ring, s->card_at, most, gain);
    return true;
}

/* Copy what the microphone heard to `s`. The lock is held. */
static bool record_part(struct sound_stream *s) {
    if (!s->record || s->paused || s->failed) return false;
    if (!s->began) {
        s->rate.at = in.passed;                 /* from now on */
        s->rate.phase = 0;
        s->began = true;
    }
    if (in.passed > s->rate.at + in.ring.size / 2) {    /* we were away too long */
        s->lost += in.passed - s->rate.at;
        s->rate.at = in.passed;
    }
    uint32_t made = mix_copy(&s->rate, &in.ring, in.passed, &s->ring, s->end, PART);
    s->end += made;
    if (s->end - s->taken > s->ring.size) {     /* nobody reads: the oldest go */
        s->lost += s->end - s->taken - s->ring.size;
        s->taken = s->end - s->ring.size;
    }
    return made > 0;
}

/* The lock is given up after each part, so that nobody waits long for it, and
   interrupts come through. A stream may go meanwhile: so the next one is found
   by its number. */
static void each_stream(bool (*part)(struct sound_stream *s)) {
    bool woke = false;
    for (int number = 0;; number++) {
        for (bool more = true; more;) {
            lock_acquire(&lock);
            struct sound_stream *s = streams;
            for (int i = 0; i < number && s; i++) s = s->next;
            if (s == NULL) {
                lock_release(&lock);
                if (woke) poll_notify();
                return;
            }
            more = part(s);
            woke |= more;
            wait_queue_wake_all(&s->waiters);   /* also for AUDIO_DRAIN, which waits for the hardware */
            lock_release(&lock);
        }
    }
}

/* Does anybody want this side of the card now? */
static bool wanted(const struct side *side) {
    bool any = false;
    lock_acquire(&lock);
    for (const struct sound_stream *s = streams; s && !any; s = s->next) {
        if (s->record != (side == &in)) continue;
        any = s->record ? !s->paused && !s->failed : to_mix(s) || (s->began && s->card_at > side->passed);
    }
    lock_release(&lock);
    return any;
}

/* One look at one side. True while the card runs. */
static bool side_work(struct side *side, bool (*part)(struct sound_stream *s)) {
    if (side->card->memory == NULL) return false;
    if (wanted(side)) {
        if (!side->running) side_start(side);
        side->wanted_tsc = tsc_now();
    }
    if (!side->running) return false;
    if (lost || !side_look(side)) {
        side_failed(side);
        side_stop(side);
        return false;
    }
    each_stream(part);
    if (tsc_now() - side->wanted_tsc > tsc_per_ms * IDLE_MS) side_stop(side);
    return side->running;
}

static void sound_thread(void *arg) {
    (void)arg;
    for (;;) {
        bool busy = side_work(&out, mix_part);
        busy |= side_work(&in, record_part);
        thread_block_timeout(busy ? CHECK_MS * 1000000ull : 1000000000ull);     /* or until wake() */
    }
}

/* There may be work: the thread looks at once, also if it was just going to
   sleep for longer. */
static void wake(void) {
    thread_unblock(worker);
}

void sound_lost(void *unused) {
    (void)unused;
    lost = true;
    lock_acquire(&lock);
    fail_streams(false);
    fail_streams(true);
    lock_release(&lock);
    poll_notify();
    if (worker) thread_unblock(worker);
    devices_changed();
    kprintf_error("sound: going on without a sound card\n");
}

void sound_init(void) {
    if (driver == NULL) return;
    worker = thread_create_paused("sound", sound_thread, NULL);
    if (worker == NULL) return;
    worker->nice = -10;                         /* a gap is heard at once, and it needs little */
    thread_resume(worker);
}

/* ---- Streams ------------------------------------------------------------------- */

int64_t sound_open(bool record, uint32_t rate, uint32_t channels, struct sound_stream **result) {
    if (rate < SOUND_MIN_RATE || rate > SOUND_MAX_RATE || channels < 1 || channels > 2) return -EINVAL;
    if (!can(record ? &in : &out)) return -ENODEV;
    struct sound_stream *s = kmalloc(sizeof(*s));
    struct frame *frames = kmalloc(STREAM_FRAMES * sizeof(*frames));
    if (s == NULL || frames == NULL) {
        kfree(s);
        kfree(frames);
        return -ENOMEM;
    }
    const struct thread *p = process_current();
    *s = (struct sound_stream){
        .record = record, .channels = channels, .owner = p ? p->id : 0, .volume = 100,
        .ring = { frames, STREAM_FRAMES },
        .rate = { .from = record ? CARD_RATE : rate, .to = record ? rate : CARD_RATE },
    };
    int all = 0, of_one = 0;
    lock_acquire(&lock);
    for (const struct sound_stream *o = streams; o; o = o->next) {
        all++;
        if (o->owner == s->owner) of_one++;
    }
    int64_t error = of_one >= MAX_OF_ONE ? -EMFILE : all >= MAX_STREAMS ? -EBUSY : 0;
    if (error == 0) {
        s->next = streams;
        streams = s;
        opened++;
    }
    lock_release(&lock);
    if (error) {
        kfree(frames);
        kfree(s);
        return error;
    }
    if (record) wake();                         /* it hears from now on, not from the first read */
    *result = s;
    return 0;
}

void sound_close(struct sound_stream *s) {
    lock_acquire(&lock);
    struct sound_stream **at = &streams;
    while (*at != s) at = &(*at)->next;
    *at = s->next;
    lock_release(&lock);
    kfree(s->ring.frames);
    kfree(s);
}

/* Wait until something changes. The lock is held. 0, or why not to go on. */
static int64_t wait(struct sound_stream *s, bool nonblock) {
    if (nonblock) return -EAGAIN;
    return wait_queue_sleep(&s->waiters, &lock) ? 0 : -EINTR;
}

/* Frames that are not mixed yet. (From a higher rate, the mixer's last step may
   have gone past the end.) */
static uint64_t waiting(const struct sound_stream *s) {
    return s->end > s->rate.at ? s->end - s->rate.at : 0;
}

int64_t sound_play(struct sound_stream *s, const void *samples, uint64_t length, bool nonblock) {
    uint32_t frame = s->channels * sizeof(int16_t);
    const uint8_t *from = samples;
    uint64_t left = length / frame;
    int64_t error = left == 0 ? -EINVAL : 0;
    lock_acquire(&lock);
    while (left > 0 && error == 0) {
        uint64_t room = s->ring.size - waiting(s);
        if (s->failed) {
            error = -EIO;
        } else if (room == 0) {
            error = wait(s, nonblock);
        } else {
            uint32_t n = room < left ? (uint32_t)room : (uint32_t)left;
            mix_from_samples(&s->ring, s->end, from, s->channels, n);
            s->end += n;
            from += n * frame;
            left -= n;
            lock_release(&lock);
            wake();
            lock_acquire(&lock);
        }
    }
    lock_release(&lock);
    return from == samples ? error : from - (const uint8_t *)samples;
}

int64_t sound_record(struct sound_stream *s, void *samples, uint64_t length, bool nonblock) {
    uint32_t frame = s->channels * sizeof(int16_t), n = 0;
    uint64_t most = length / frame;
    int64_t error = most == 0 ? -EINVAL : 0;
    lock_acquire(&lock);
    while (n == 0 && error == 0) {
        uint64_t here = s->end - s->taken;
        if (here > 0) {
            n = here < most ? (uint32_t)here : (uint32_t)most;
            mix_to_samples(samples, s->channels, &s->ring, s->taken, n);
            s->taken += n;
        } else {
            error = s->failed ? -EIO : wait(s, nonblock);
        }
    }
    lock_release(&lock);
    return n > 0 ? (int64_t)n * frame : error;
}

/* Frames, at the stream's rate, that were written and not heard yet, or that
   came and were not read. The lock is held. */
static int64_t queued(const struct sound_stream *s) {
    if (s->record) return (int64_t)(s->end - s->taken);
    uint64_t mixed = s->began && s->card_at > out.passed ? s->card_at - out.passed : 0;
    return (int64_t)(waiting(s) + (mixed * s->rate.from + CARD_RATE - 1) / CARD_RATE);
}

static int64_t drain(struct sound_stream *s, bool nonblock) {
    int64_t error = s->record || s->paused ? -EINVAL : 0;
    while (error == 0 && queued(s) > 0) error = s->failed ? -EIO : wait(s, nonblock);
    if (error == 0) s->began = false;           /* what comes next is not late */
    return error;
}

int64_t sound_control(struct sound_stream *s, uint32_t command, int64_t value, bool nonblock) {
    int64_t result = 0;
    bool takes_value = command == AUDIO_PAUSE || command == AUDIO_VOLUME;
    if (!takes_value && value != 0) return -EINVAL;
    lock_acquire(&lock);
    switch (command) {
    case AUDIO_DRAIN:
        result = drain(s, nonblock);
        break;
    case AUDIO_DROP:
        if (s->record) s->taken = s->end;
        else s->rate.at = s->end;
        wait_queue_wake_all(&s->waiters);
        break;
    case AUDIO_PAUSE:
        if (value != 0 && value != 1) result = -EINVAL;
        else if (s->paused != (value == 1)) {
            s->paused = value == 1;
            if (s->record || !s->paused) s->began = false;  /* it goes on from then, and was not late */
        }
        break;
    case AUDIO_VOLUME:
        if (s->record || value < 0 || value > 100) result = -EINVAL;
        else s->volume = (uint32_t)value;
        break;
    case AUDIO_QUEUED:
        result = queued(s);
        break;
    case AUDIO_LOST:
        result = (int64_t)s->lost;
        break;
    default:
        result = -EINVAL;
    }
    lock_release(&lock);
    if (command == AUDIO_PAUSE) wake();
    if (command == AUDIO_DROP) poll_notify();
    return result;
}

int sound_poll(struct sound_stream *s) {
    lock_acquire(&lock);
    int r = s->failed ? POLLERR : 0;
    if (s->record && s->end > s->taken) r |= POLLIN;
    if (!s->record && s->ring.size - waiting(s) >= POLL_ROOM) r |= POLLOUT;
    lock_release(&lock);
    return r;
}

/* ---- The volume ----------------------------------------------------------------- */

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

/* ---- For `sound` ------------------------------------------------------------------ */

void sound_list(void) {
    if (driver == NULL) {
        kprintf("No sound card.\n");
        return;
    }
    driver->list();
    kprintf("Sound: %s%s; volume %u\n", lost ? "cut off" : out.running ? "playing" : "idle",
            in.running ? ", recording" : "", volume);
    kprintf("Streams: %lu opened, ran dry %lu times; %lu s played, %lu s recorded; the card failed %lu times\n",
            opened, ran_dry, frames_played / CARD_RATE, frames_recorded / CARD_RATE, failures);
    sound_wav_list();
    /* Printing may sleep, so the facts are copied first. */
    static const char *const words[2] = { "plays", "records" };
    for (int number = 0;; number++) {
        lock_acquire(&lock);
        const struct sound_stream *s = streams;
        for (int i = 0; i < number && s; i++) s = s->next;
        struct sound_stream now = s ? *s : (struct sound_stream){ 0 };
        lock_release(&lock);
        if (s == NULL) return;
        kprintf("  process %d %s: %u Hz, %u channel%s, volume %u%s\n", now.owner, words[now.record],
                now.record ? now.rate.to : now.rate.from, now.channels, now.channels == 1 ? "" : "s", now.volume,
                now.failed ? ", failed" : now.paused ? ", paused" : "");
    }
}
