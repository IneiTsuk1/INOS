/* Sound: playing it, recording it, and WAV files (docs/app-api.md).

   A stream is a descriptor that takes samples, or gives them: 16 bits, signed,
   and with two channels the left one first. Any program may have one, at any
   rate from 4000 to 192000 Hz; the kernel mixes them all. An app needs the
   permission "sound" to play and "microphone" to record (EACCES).

       int stream = audio_open(AUDIO_PLAY, 44100, 2);
       if (stream < 0 || audio_play(stream, samples, bytes) < 0) ...
       audio_finish(stream);

   poll works on a stream: POLLOUT when there is room, POLLIN when something was
   heard. With O_NONBLOCK (fcntl) nothing here waits (EAGAIN). */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sys/types.h"
#include "inos/abi.h"

/* `direction`: AUDIO_PLAY or AUDIO_RECORD. -1 with errno ENODEV: there is no
   sound card, or no microphone; EMFILE: this program has 8 streams already. */
int audio_open(int direction, unsigned rate, unsigned channels);

/* Play all of it: waits while the stream has a third of a second or so to play
   already. A write does the same, but may take only a part. 0, or -1. */
int audio_play(int stream, const void *samples, size_t bytes);

/* Wait until everything has been heard, and close. (close alone ends a sound at
   once.) 0, or -1: it is closed then too. */
int audio_finish(int stream);

int audio_drop(int stream);                     /* forget what was not heard, or not read, yet */
int audio_pause(int stream, bool paused);
int audio_volume(int stream, int volume);       /* 0 to 100: of this stream alone */
/* Frames (a sample for each channel) that wait to be heard, or to be read. */
int64_t audio_queued(int stream);
/* How often a stream that plays ran dry; how many recorded frames were lost,
   because nobody read them in time. */
int64_t audio_lost(int stream);

/* How loud the whole machine plays, 0 to 100; -1: there is no sound card. */
int volume_get(void);
void volume_set(int volume);        /* until the next start; "volume" in .desktop is what stays */

/* ---- WAV files: 16-bit PCM, one or two channels ---- */
struct wav {
    int fd;
    unsigned rate, channels;
    uint64_t length;                /* bytes of samples: in the file, or written so far */
    uint64_t left;                  /* of those, not read yet */
    bool made;                      /* by wav_create */
};

/* 0, or -1. errno EINVAL: it is no WAV file; ENOTSUP: another kind than above. */
int wav_open(struct wav *w, const char *path);
ssize_t wav_read(struct wav *w, void *samples, size_t bytes);      /* 0 at the end */

int wav_create(struct wav *w, const char *path, unsigned rate, unsigned channels);
int wav_write(struct wav *w, const void *samples, size_t bytes);

int wav_close(struct wav *w);                   /* 0, or -1: not all of it was saved */
