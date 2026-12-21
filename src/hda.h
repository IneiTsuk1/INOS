#pragma once
#include <stdbool.h>

/* Intel High Definition Audio (item 53): the sound hardware of most PCs
   since 2004, and QEMU's ich9-intel-hda / intel-hda devices. The
   controller moves samples between memory and "codecs" on an HDA link;
   a codec is a tree of widgets (converters, mixers, pins) driven with
   commands ("verbs"). This driver finds the first output path on the
   first codec (a DAC to an output pin) and plays one stream through it,
   from a ring of samples in memory that the controller reads round and
   round. It uses no interrupts: sound.c checks how far the controller
   got. It registers itself with sound.c, which feeds the ring. */

/* Find a controller, reset it, find a codec and an output path, and
   register with sound.c. False if there is none (QEMU: add
   -device ich9-intel-hda -device hda-output). */
bool hda_init(void);
