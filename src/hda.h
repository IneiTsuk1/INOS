#pragma once
#include <stdbool.h>

/* Intel High Definition Audio (item 53): the sound hardware of most PCs
   since 2004, and QEMU's ich9-intel-hda / intel-hda devices. The
   controller moves samples between memory and "codecs" on an HDA link;
   a codec is a tree of widgets (converters, mixers, pins) driven with
   commands ("verbs"). This driver finds an output path (a DAC to an
   output pin) and a recording path (a pin, a microphone if there is one, to an
   ADC), on whichever codecs have them. Each has one stream and a ring of samples
   in memory that the controller reads, or fills, round and round. It uses no
   interrupts: sound.c checks how far the controller got. It registers itself
   with sound.c, which mixes what programs play into the ring. */

/* Find a controller, reset it, find a codec with an output or an input, and
   register with sound.c. False if there is none (QEMU: add
   -device ich9-intel-hda -device hda-duplex). */
bool hda_init(void);
