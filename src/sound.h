#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Sound (item 53), apart from any one sound card. Programs open streams
   (audio_open, sys_audio.c), as many at once as they like, each with a rate of
   its own: this mixes those that play into one, and gives what the microphone
   hears to all that record.

   A driver has rings of memory that its hardware plays, or fills, round and
   round, and tells how far it has got. One thread looks every few milliseconds
   and works a little ahead of it. That thread alone calls the driver. */

/* One direction of a card. `memory` NULL: it has none. */
struct sound_ring {
    uint8_t *memory;                /* 16-bit stereo samples                 */
    uint32_t size;                  /* bytes: a power of two, 64 KiB is good */
    /* Go from the ring's start, at `rate` frames a second. False if the
       hardware cannot. */
    bool (*start)(uint32_t rate);
    void (*stop)(void);
    /* The byte in the ring that the hardware plays or fills next. */
    uint32_t (*position)(void);
};

struct sound_driver {
    const char *name;               /* "Intel HD Audio" */
    struct sound_ring play, record;
    void (*list)(void);             /* print what the hardware is (`sound`) */
};

/* A driver found its hardware (only the first one is used). */
void sound_register(const struct sound_driver *driver);

/* The card was cut off (guard_on_cut): every stream ends with an error. */
void sound_lost(void *unused);

/* Can we play, or record? And the card's name, or NULL. */
bool sound_present(void);
bool sound_can_record(void);
const char *sound_name(void);

/* Start the sound thread, if a driver registered. */
void sound_init(void);

/* ---- Streams ----
   What is written or read is 16-bit samples, `channels` (1 or 2) for each
   frame. A stream is one descriptor's: calls may come from several threads,
   but nobody may use it after sound_close. */
struct sound_stream;

#define SOUND_MIN_RATE 4000
#define SOUND_MAX_RATE 192000

/* 0, or -EINVAL, -ENODEV (no card, or no microphone), -EMFILE (this program has
   too many), -EBUSY (all programs together), -ENOMEM. */
int64_t sound_open(bool record, uint32_t rate, uint32_t channels, struct sound_stream **out);
/* What had not played yet does not. */
void sound_close(struct sound_stream *s);

/* The bytes taken or given: whole frames, and at least one. Playing waits while
   the stream is full, and recording while it is empty, or -EAGAIN. -EINTR; -EIO
   if the card failed. */
int64_t sound_play(struct sound_stream *s, const void *samples, uint64_t length, bool nonblock);
int64_t sound_record(struct sound_stream *s, void *samples, uint64_t length, bool nonblock);

/* AUDIO_ commands (inos/abi.h). */
int64_t sound_control(struct sound_stream *s, uint32_t command, int64_t value, bool nonblock);
int sound_poll(struct sound_stream *s);

/* ---- Files in /dev ---- */

/* /dev/audio (sound_wav.c): what is written there is a WAV file. `offset` 0
   starts a new one, after what was written before has played. The bytes taken,
   or -1 (no card, not a 16-bit PCM WAV). */
int64_t sound_write(uint64_t offset, const void *data, uint64_t length);

/* /dev/volume: how loud everything plays, 0 (silent) to 100, as text such as
   "70\n". It works on the samples, so it is the same with every sound card;
   what is mixed already (an eighth of a second) keeps its volume. */
int64_t sound_volume_read(uint64_t offset, void *buffer, uint64_t length);
int64_t sound_volume_write(uint64_t offset, const void *buffer, uint64_t length);

/* The card, and what has been played (`sound`). */
void sound_list(void);
void sound_wav_list(void);
