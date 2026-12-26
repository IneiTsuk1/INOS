#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Playing sound (item 53), apart from any one sound card. A driver gives
   a ring of memory that its hardware plays round and round as 16-bit
   stereo samples, and tells how far it has got; sound.c keeps the ring
   filled ahead of the hardware, and fills what was played with silence
   so nothing old plays again.

   What is written to /dev/audio is a WAV file: the header (at offset 0)
   says the rate and the channels, and the samples follow. Writes wait
   while the ring is full, so a program writes as fast as it likes and
   the sound plays at its own speed. Once everything written has played,
   the stream stops by itself. */

struct sound_driver {
    const char *name;
    uint8_t *ring;                  /* what the hardware plays            */
    uint32_t ring_size;             /* bytes                              */
    /* Play the ring from its start at `rate` samples per second, 16-bit
       stereo. False if the hardware cannot play that rate. */
    bool (*start)(uint32_t rate);
    void (*stop)(void);
    /* The byte in the ring the hardware plays next. */
    uint32_t (*position)(void);
    /* Print what the hardware is (`sound`). */
    void (*list)(void);
};

/* A driver found its hardware (only the first one is used). */
void sound_register(const struct sound_driver *driver);

/* The card was cut off (guard_on_cut): what is playing ends, and nothing plays
   from now on. */
void sound_lost(void *unused);

/* Is there a sound card? */
bool sound_present(void);

/* /dev/audio's write: `offset` 0 starts a new WAV file. Returns the
   bytes taken, or -1 (no card, not a 16-bit PCM WAV, a rate the card
   cannot play). */
int64_t sound_write(uint64_t offset, const void *data, uint64_t length);

/* /dev/volume: how loud everything plays, 0 (silent) to 100, as text such as
   "70\n". It works on the samples, so it is the same with every sound card;
   what is in the ring already (a third of a second) keeps its volume. */
int64_t sound_volume_read(uint64_t offset, void *buffer, uint64_t length);
int64_t sound_volume_write(uint64_t offset, const void *buffer, uint64_t length);

/* Start the sound thread, if a driver registered. */
void sound_init(void);

/* The card, and what has been played (`sound`). */
void sound_list(void);
