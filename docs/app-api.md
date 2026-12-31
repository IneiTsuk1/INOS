# What an app can ask of the system

One interface for each thing, whatever the hardware, so that no program has to know
a sound card, a disk driver or a file in `/proc`. Each is a header of the C library
(`user/lib`), which says what every function does. This page says which there are, what
they need, and how to begin with them.

| To | Header | An app needs | Who uses it here |
| --- | --- | --- | --- |
| [Play and record sound](#sound) | `audio.h` | `sound`, `microphone` | `play`, `record`, quick settings |
| [Tell the user something](#notifications) | `inos.h` | nothing | Settings |
| [Read and save files](#files) | `files.h`, `dialog.h` | `files-read`, `files` | the Text Editor, Files |
| [See which devices there are](#devices) | `device.h` | nothing | `devices` |
| [See the disks](#disks-and-the-network) | `storage.h` | nothing | Disks |
| [See the network](#disks-and-the-network) | `netinfo.h` | nothing | Network, quick settings, Settings |
| [Remember its own settings](#settings) | `settings.h` | nothing | the Calculator, the Web Browser |
| [Log out, restart, switch off](#power) | `power.h` | `all` | |
| [Know the machine](#system-information) | `machine.h` | nothing | System Monitor, Settings |
| [Write to the system log](logging.md) | `log.h` | nothing | the services, Log Viewer |
| [Open windows](gui-api.md) | `ui.h` and others | nothing | every app |

The permissions are those of the app's [manifest](apps.md#permissions). The kernel and
the desktop check them, never the library: a program that goes past these headers gets no
further. A program that is not an app has no such limits.

They all answer as POSIX does: -1 (or `NULL`, or `false`) and `errno`. `EACCES` and `EPERM`
mean a permission is missing, `ENODEV` that there is no such device.
Everything here works on a machine without the device; show that, and do not end.

## Sound

```c
#include "libc.h"
#include "audio.h"

int beep(void) {
    static short samples[44100 / 5];                    /* a fifth of a second */
    for (int i = 0; i < 44100 / 5; i++) samples[i] = (short)(8000 * sin(i * 6.2832 * 440 / 44100));
    int stream = audio_open(AUDIO_PLAY, 44100, 1);      /* one channel */
    if (stream < 0) return -1;                          /* ENODEV: no sound card */
    audio_play(stream, samples, sizeof(samples));
    return audio_finish(stream);                        /* waits until it was heard */
}
```

Recording is the same the other way round: `audio_open(AUDIO_RECORD, rate, channels)`, then
`read`. `wav_open` and `wav_create` read and make WAV files; `user/commands/play.c` and `user/commands/record.c`
are whole programs.

- Samples are 16 bits, signed. The rate is 4000 to 192000 Hz, whatever the card can do:
  the kernel changes it.
- Any number of programs play at once, up to 32 streams together and 8 in one program.
- A stream holds a third of a second at 48 kHz. `audio_play` waits for room. In a program with a window, make
  the stream `O_NONBLOCK` and `poll` it next to the window, or give the sound a thread of its own.
- `audio_volume` is for one stream. How loud the machine is belongs to the user: `volume_get` and
  `volume_set`, for a program that shows a slider.
- The microphone has a permission of its own, `microphone`. **It limits apps, not users**: every other
  program of any user may record.
- There is nothing on the screen yet that says that something records; `sound` in the
  kernel's shell lists every stream, with its process.

How it works is in [hardware.md](hardware.md#sound). `/dev/audio`, which takes a WAV
file, is still there for scripts.

## Notifications

`notify("Backup", "All files are copied", "disks")` from `inos.h`, with or without a window: a
title (31 bytes), a line of text (71) and the name of an icon. It shows for a moment, unless
the user wants quiet, and quick settings keep it.

An app that does without some permission is not taken at its word about who it is: the desktop shows
the app's own name and icon, puts a different title in front of the text, and keeps only the
newest five. So it cannot pass for the system, or push out what others said.

## Files

- **To let the user choose:** `dialog_open_file` and `dialog_save_file` in `dialog.h`. They run in the app itself,
  so they show only what its permissions let it read.
- **To read all of one:** `files_load(path, most, &length)`. It gives up on a file that is too big, and on what
  is no file.
- **To save one:** `files_save(path, data, length)`. The old file stays until the new one is
  complete, so a full disk or a power cut does not cost the user their text.
- **Whole folders:** `files_copy`, `files_move`, `files_delete`, with progress and a way to stop; `trash.h`
  for what the user deletes.
- Anything else is POSIX: `open`, `fopen`, `readdir`, `stat` ([userland.md](userland.md)).

## Devices

```c
struct device mice[4];
int count = devices_list("mouse", mice, 4);     /* NULL: of every class */
```

A device has a class, a name, a state and a model, and says whether it can be pulled out. The classes are
`display`, `speaker`, `microphone`, `disk`, `partition`, `network`, `keyboard` and `mouse`. Skip those
that you do not know: there will be more.

`devices_watch` gives a descriptor that `poll` finds readable when a device comes, goes or changes its state,
such as a USB stick or the network cable. `device.h` has the loop. `devices -w` in a terminal
shows it at work.

The list only says what there is. To use a device a program goes through the interface for its kind:
sound streams, files and mounts, sockets, windows. None of them gives a program the hardware itself.

In the kernel, `kernel/drivers/core/devices.c` makes the list (`/proc/devices`) by asking the parts that know: the block devices, the sound
card, the network card and so on. A driver for a new kind adds its line there and calls
`devices_changed` when something happens. A driver for a new disk or sound card needs nothing: it shows
up through the interface that it registers with.

## Disks and the network

`volumes_list` (`storage.h`) gives each disk and partition with its size, where it is
mounted, how full it is, whether it failed, what it holds and whether that is inos's own. `network_look` (`netinfo.h`) gives the card, the cable, the addresses and the traffic.
Both are looks at one moment: look again after `devices_watch` says so, or every few seconds for what is
counted.

To talk over the network, an app uses sockets (`inos.h`, [network.md](network.md)) and needs `network`.
Mounting disks and changing addresses is root's: `mount`, `net_configure`, and `admin.h` to ask for the
password.

## Settings

```c
char saved[8];
bool degrees = app_setting_get("degrees", saved, sizeof(saved)) && strcmp(saved, "on") == 0;
...
app_setting_set("degrees", degrees ? "on" : "off");
```

For a program in an app's folder, with any permissions or none. The desktop keeps the settings, so this needs no permission
for files, and one app cannot see or change another's.

- They are lines of `name = value` in `~/.settings/NAME`, which the user can read and change. NAME is the app's
  short name. The folder is closed to other users.
- What the user has not set comes from `/etc/settings/NAME`, if there is one: that is for whoever looks after
  the machine.
- A name has up to 31 letters, digits, `.`, `-` and `_`; a value is one line of up to 87 bytes. An app has about 8 KiB.
  More than that is a file.
- Set one when the user changes it, not all of them at the end: a program may be ended.
- There may be no answer (no desktop, nothing set yet), so have a value of your own ready.

How the desktop knows which app asks: the kernel remembers from which app's folder a program came, and gives that to the server with
the connection (`channel_app`, system call 218). The program itself is not asked. The app must also be the
installed one with that name, so a copy of its folder elsewhere gets nothing.

The colours, the text size and the wallpaper are the user's, for all programs: `theme.h` reads them, and
only the Settings app changes them.

## Power

`power_request(POWER_LOG_OUT)`, `POWER_RESTART`, `POWER_OFF` or `POWER_SLEEP` (`power.h`). Every program with a window is asked to close first,
so that the user can save; not for `POWER_SLEEP`, after which they all go on. Only a program with all of the user's rights may ask; an app with
fewer gets `EPERM`.

A sleep ([power.md](power.md)) looks to a program like a long wait: `CLOCK_MONOTONIC` goes on, so timeouts have passed
afterwards, and whoever is at the other end of a connection may have given up.

There is no battery level and no way to dim the screen: inos has no drivers for them. When it has, they
belong in this header.

## System information

`machine_describe` (`machine.h`) says what the machine is: the system's version, the processor, the memory, how
long it runs. `machine_look` says what it does: how busy each processor is, how much each disk and
the network move, and every program with its memory and its share. Call it about once a second on the same `struct machine`.

What programs and services had to say is in the system's log, which is a subject of its own.

## What stays the same

As for [windows](gui-api.md#what-stays-the-same): a program that is built already keeps working, because the system calls
([abi.md](abi.md)) and the messages to the desktop (version 4) do not change; and its source keeps compiling, because functions keep
their arguments, and structures only get new fields. So set and read those by name.

Read these things through the headers and not from `/proc`: the files there may get new lines and columns.

## Tests

| Test | What it checks |
| --- | --- |
| `run audiotest` | Streams: mixing, waiting, pausing, recording, permissions, WAV files. `tests/check_audio.py` then looks for two tones at once in what QEMU's sound card played |
| `run devicetest` | Devices, disks, the network, the machine; loading and saving files |
| `run apptest desktop` | Settings and notifications of an app without permissions, and a false one |
| `make unit` | The arithmetic of mixing (`kernel/drivers/audio/mix.c`) |
| `make usbtest` | `devices -w` sees a stick come and go |
| `make hwtest` | The same for the network cable |
| `run fuzz`, `run calltest` | The new system calls, with wrong arguments |

What begins with `run` is part of the self-test, `make selftest`.
To hear it yourself: `make run-hw`, then `play /sounds/tone.wav` in two terminals. That starts
QEMU with a sound card that has a microphone.
