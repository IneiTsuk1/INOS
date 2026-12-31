# Graphics cards

Without a driver for the graphics card, the screen is a piece of memory that the firmware set
up, and the CPU copies every changed pixel there. With one, the card fetches the picture itself,
draws the pointer over it, and shows a whole frame at once.

```
 display server    draws in a picture in RAM, then display_show(the parts that changed)
                        |
                        |  or display_draw(what the card shall draw)
 display.c              |  who has the screen, keyboard and mouse
 drawing.c              |  checks what the card shall draw
 gfx.c                  |  the card, or else the CPU copies
                   gpu.h: start, show, update, draw, pointer, blank, stop, halt
                        |                                   |
 virtio_gpu.c      QEMU's card                          intel_gpu.c   Intel's Bay Trail
 virgl.c           drawing with its 3D kind            intel_render.c  and drawing with it
 virtio_pci.c      registers and queues of any modern virtio device
```

| Card | Driver | State |
| --- | --- | --- |
| QEMU's virtio-gpu, as a VGA card (`-vga virtio`) | `kernel/drivers/graphics/virtio_gpu.c` | works |
| The same with 3D (`virtio-vga-gl`) | `kernel/drivers/graphics/virtio_gpu.c`, `kernel/drivers/graphics/virgl.c` | works, and draws the desktop |
| Intel's Bay Trail (Celeron N2800 to N2940, Pentium N3500, Atom Z3700, ...) | `kernel/drivers/graphics/intel_gpu.c`, `kernel/drivers/graphics/intel_render.c` | shows pictures on one laptop (Celeron N2840). That it draws the desktop was checked only on a simulated card so far: see below |
| Any other | | the firmware's framebuffer, as before |

Programs always draw their windows with the CPU. The desktop puts them together, with shadows, fades and glass: with QEMU's 3D card
or Intel's the card does that, and with the others the CPU.

## Who has the screen

The card works only while a display server has the screen. The text console, the picture while inos
starts, and a panic draw on the firmware's framebuffer, which needs no driver.

| When | What happens |
| --- | --- |
| `display_open` | `start`: the card says what size its monitor likes, and the picture is made in that size. `show`: the monitor shows it |
| `display_show`, `display_present` | `update`: the card copies those parts, and shows them together. The call returns when it is done, so nobody draws in what it is still reading |
| `display_draw` | `draw`, if the card can: see below |
| `display_cursor` | `pointer`: a command in a queue of its own. Nobody waits for it |
| The machine sleeps | `blank`: the monitor is off |
| The display is closed, or its program ends | The console draws its text, then `stop`: the framebuffer is back |
| A panic | `halt`: the same, without taking a lock |
| The card is cut off, gives an error, or does not answer for 2 seconds | `stop`, and the CPU copies from then on |

So the desktop can have another size than the text console. If the card fails while the desktop is
larger than the framebuffer, only the part that fits shows, until the desktop starts again.

The smallest size is 1024 x 768, whatever the monitor says. If there is no memory in one piece for a large picture,
it has the framebuffer's size. A window that is made larger while inos runs changes nothing until the display
is opened again.

## Drawing by the card

`display_draw` takes a list of commands (`struct display_draw` in `include/inos/abi.h`), which the card does in that order.

| Command | |
| --- | --- |
| `DRAW_NEW`, `DRAW_FREE`, `DRAW_FORGET` | A picture that the card keeps, with alpha; it is not needed any more; none is |
| `DRAW_UPLOAD` | New pixels for a part of it |
| `DRAW_PICTURE`, `DRAW_FILL` | Draw a part of it, or a colour, over what is there |
| `DRAW_GLASS` | Blur what is there, tint it, and round the corners |
| `DRAW_KEEP`, `DRAW_BACK` | Remember what is there, and draw it over what came since, with less alpha: this is how something fades |
| `DRAW_SHOW` | The monitor shows these parts from now on. They come last, so nobody sees half a frame |

- **No commands of the card itself.** A program cannot send those, so it cannot make the card read or
  write something else. `kernel/drivers/graphics/drawing.c` checks every number before a driver sees it: each part is inside its picture
  or the screen, the pictures exist, and all of them together have at most 64 million pixels.
- **Pixels go through the display's memory**, the one that `mmap` gives. It is no picture while the card
  draws, so it needs no memory of its own, and the card can read nothing else of the program.
- **When the card fails or is cut off**, the program gets `EIO` or `ENOTSUP`, and in any case an `INPUT_SCREEN` event. It then
  draws everything again, in the display's memory. The desktop does (`user/desktop/desktop/card.c`).
- **The desktop** keeps one picture for each window, with its frame and shadow on it, one for the wallpaper, and two for each panel. They
  are drawn by the same functions as without a card, but only when they change. Moving a window, or fading a menu,
  sends no pixels.
- **`gfx draw off`** has the CPU draw while the same card shows it, and `gfx draw on` the card again: to
  compare. `gfx info` says who draws, and how long a frame takes.

## virtio-gpu

- **Matching:** only a card that is also a VGA card, and has the firmware's framebuffer in its own memory. Its
  reset brings that framebuffer back, which is how `stop` and `halt` work.
- **Commands** go in a queue, up to 32 at once, each with room for its answer. An interrupt says when they are
  done. All copies of a frame come before the first part is shown.
- **Memory:** the card may read the picture and nothing else of ours, for as long as it shows it (`dma_allow`,
  [hardware.md](hardware.md#devices-reach-only-their-own-memory-iommu)).
- **No refresh signal:** the card does not say when the monitor starts a new picture, so the desktop keeps
  its own pace of 60 frames a second.
- **With 3D** (`virtio-vga-gl`) the driver sends commands of virgl, the language of QEMU's host library, which has the host's
  graphics card do them: rectangles with a picture on them, and small programs (shaders) for the blur and the glass. They do the same
  sums as `user/desktop/desktop/glass.c`. The host says "done" also to what it could not do. So one of each kind is
  drawn first and read back; if a colour is wrong, the log says so and the CPU draws.
- **If the 3D card is cut off** while it shows the desktop, its screen stays as it is.
- **Before each reset the card is told to show nothing.** QEMU 8.2 needs that. While its window shows the VGA card, it now
  and then waits for our CPU, which waits for QEMU to do the reset: about 1 start in 20 hung, also with the card without
  3D. And the one with 3D crashed ("eglMakeCurrent failed") when it was reset with a picture of ours on it.

## Intel's Bay Trail

The graphics in the processor, PCI 8086:0f30 to 0f33. QEMU has no such card, so this driver was written from
Intel's manual (Open Source PRM, Bay Trail) and with the register numbers checked against Linux's driver.

- **The firmware's mode stays.** The panel, its clocks and its size are as the firmware left them. The driver only
  changes which picture the display engine reads, so `stop` is a few register writes, and works in a panic.
- **Two pictures of its own.** While one shows, the other gets the parts that changed, and those of the frame before.
  Then the address changes, which counts from the next refresh on: no half-drawn frames, and at most one frame
  for each refresh of the screen.
- **The blitter copies**, from the desktop's picture to the card's. It is tried each time the display is opened, and
  its first whole frame is compared; the log says what was wrong. If it copies something wrong, or does not finish within half a second, the CPU copies, and all the rest goes on.
- **The pointer** is the card's cursor, which moves without anything being drawn again.
- **Sleep:** the picture is off, and the panel's light too.
- **Where the pictures are:** in the first 256 MiB of the card's own addresses. The display engine reaches only 512 MiB: with
  pictures at 1 GiB, a real Celeron N2840 showed black with coloured lines, although the blitter had copied everything.
- **Memory:** the card gets addresses of its own for each page (its GTT). Those of the desktop's picture are
  read-only, and gone after `stop`. Bay Trail has no IOMMU, so nothing else holds the card back.
- **The blitter remembers those addresses.** Before each frame it is told to forget them (`MI_FLUSH_DW` with the TLB bit),
  which it does only if the same command writes a number too. Without that, the N2840 copied the first frame from where
  the trial's picture had been, and the CPU had to take over. The simulated card has the same rule.
- **The CPU's caches:** the display engine does not look in them, so the CPU writes back what it wrote (`clflush`).
  Only the blitter's way to the desktop's picture sees the caches.
- **No interrupts:** the driver looks whether the blitter is done, and counts the screen's refreshes.

It leaves the card alone, and says why in the log, if two screens are on, if the framebuffer is not a plain one of 32 bits, or
if the screen is smaller than 1024 x 768 or larger than 4096 x 4096. `drivers cut` takes the screen away with the card, because the
firmware's framebuffer is read by the same device.

### Drawing with it

`intel_render.c` carries out the desktop's list ([above](#drawing-by-the-card)) with the chip's 3D engine.

- **Everything is a rectangle with a small program for its pixels** (a shader): one copies a picture or fills, and glass needs three more,
  which make the picture under it smaller, blur that, and put it on the screen with tint, light and round corners. They do
  what `virgl.c`'s do, so when the look of the glass changes in `user/desktop/desktop/glass.c`, change both.
- **The shaders are made in advance.** Their source is in `tools/intel_shaders/`; Mesa's compiler (Linux's graphics driver) made the
  chip's own code of it, and `tools/intel_shaders.py` puts that in `intel_shaders.h`. `tools/intel_shaders/compile.c` says how. Building inos needs none of that.
- **The commands are those that Mesa gives this chip** for its own rectangles, in the same order. Each list sets up
  everything again, so nothing depends on what was there before.
- **It draws on a picture of its own**, and the blitter copies the parts that changed to the frame that does not show. So
  frames change as before, and without the blitter the card does not draw.
- **A trial first.** Each time the display is opened it draws a small picture with everything in it, which the CPU looks at. If that is wrong, or a list is not
  done in half a second, the log says so, the 3D engine is off, and the CPU draws. The rest goes on.
- **Addresses:** what it draws on, and the desktop's pictures, are above the first 256 MiB of the card's addresses, which the display engine never reads.

## Another card

Fill in a `struct gpu` (`kernel/drivers/graphics/gpu.h`) and call `gpu_add` from the driver's `probe`; [drivers.md](drivers.md) has the
rest. A card that can draw also has `draw`, and sets `draws`; without them the CPU draws. `stop` may be called at any time, never sleeps, and must bring the framebuffer back. That is what
makes a driver safe to try: whatever goes wrong, there is a screen to say so on.

## Try it

`make run` has the card; `make VGA=std run` has none, and `make GL=1 run` has the one with 3D (Ubuntu: `qemu-system-gui`,
`qemu-system-modules-opengl` and `libegl1`). `gfx info` says which one is used, how many frames it showed, and
how long they took. With `nogpu` on the kernel's command line no card is used (the USB stick has a menu entry for it). `drivers` counts what it did wrong, and `drivers cut BB:DD.F` takes it away.

A larger desktop, with or without `GL=1`:

| | |
| --- | --- |
| `make FULL=1 run` | The whole monitor, in its own size. Ctrl+Alt+F leaves full screen, and Ctrl+Alt+G lets go of the mouse |
| `make RES=1920x1080 run` | A window of that size |

Both use QEMU's SDL window (Ubuntu: `qemu-system-gui`). The GTK window, which QEMU opens otherwise, tells the card its own
small size when it opens, so there the desktop has 1024 x 768 and is only made larger with the window.

How long it takes to show a whole screen of 1280 x 800 (`run displaytest`, with QEMU's emulated CPU):

| | |
| --- | --- |
| `VGA=std`, the CPU copies | 17.8 ms |
| `VGA=virtio` | 0.4 ms |

An emulated CPU copies slowly and the card is the host's own code, so on a real CPU, or with KVM, the
difference is much smaller.

How long the desktop takes for a frame, `gfx draw on` and `off`, with `virtio-vga-gl` at 1024 x 768. Here too the CPU is an emulated
one, and the card is a processor of the host:

| | The CPU | The card |
| --- | --- | --- |
| The launcher, fading in and out over a window of 800 x 560 | 30 ms | 8 ms |
| Moving that window | 8.8 ms | 6.4 ms |

## How fast is it

`windows bench`, in the desktop's Terminal, draws a few windows of its own for about ten seconds, first by the processor and then by the graphics card,
and prints how long a frame took. The other windows are back afterwards. It draws with the desktop's own functions, and the same on every
computer with a screen of that size, so two computers, or two versions of inos, can be compared.

| | |
| --- | --- |
| The whole desktop, 3 windows | Everything drawn again, as when the workspace changes |
| A window that moves | What changed, and what was under it |
| A window with a new picture | 640 x 400 new pixels in each frame, as for a film. The card needs a copy of them |
| The launcher, fading in | A large piece of glass, with its blur |
| Whole frames shown in a second | The whole desktop with all that belongs to showing it. A real card shows no more than its monitor does, mostly 60 |

The first four are without showing the frame, because a card waits for the monitor then. For the card, `-` stands for one that cannot draw,
or was told not to (`gfx draw off`). In QEMU, `make GL=1 run` has a card that draws; its numbers say how fast the host is.

## Tests

- **`make unit`, `intel_gpu_*`:** `tests/unit/test_intel_gpu.c` plays a Bay Trail card: it has the registers, follows the page
  table, carries out the ring, and compares every pixel of what the monitor would show. `tests/unit/intel_3d.c` is its 3D engine: it knows the
  commands that the driver uses and no others, runs the shaders' code, and notices what is read before it was written back. Lists of random
  drawings have to look as if the CPU had drawn them (at most 3 of 255 apart). It checks our side only: what
  the real card does with caches and time it cannot say.
- **Self-test:** runs with the card. `displaytest` shows many parts at once, and moves the pointer faster than
  the card can follow.
- **`make gltest`:** the 3D card. It compares what the card draws with what the CPU draws, in seven scenes (`gfx draw off`), runs `windows bench` and
  `displaytest` with every wrong command, and gives the screen back in all ways.
- **`tests/hwtest.py`, `test_graphics_card`:** the desktop in the monitor's size, sleep, the console after the
  desktop, a killed display server, a card that is cut off, and a panic. The other tests there have no card.
