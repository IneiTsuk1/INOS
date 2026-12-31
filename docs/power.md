# Power: the speed of the CPUs, and sleep

Switching off and restarting are in [session.md](session.md) (who asks whom) and [hardware.md](hardware.md) (ACPI).

**Neither has run on a real machine yet.** QEMU has none of the registers for the speed, so what is tested is the
arithmetic (`tests/unit/test_cpupower.c`), and that a register that is not there does no harm.

## How fast the CPUs run

`kernel/arch/x86_64/cpu/cpupower.c`. A CPU that runs faster takes more power for the same work. There are three ways to set it, and
`cpupower_find` takes the first that fits:

| `method` | Which CPUs | Who chooses |
| --- | --- | --- |
| `hwp` | Intel from Skylake on that say so in CPUID leaf 6 | The CPU. It is told what matters more, speed or power |
| `speedstep` | Intel from Sandy Bridge on: only the models in `speedstep_model`, because the registers differ | The kernel |
| `pstates` | AMD from Zen on (family 0x17) | The kernel |

Where the kernel chooses, a thread looks 10 times a second at how busy each CPU was. From 80 percent on it gets its
highest speed, below that one in proportion.

| Mode | |
| --- | --- |
| `balanced` | As above. So after a start |
| `performance` | Always the highest |
| `powersave` | Always the lowest; with `hwp`, a strong wish for it |

`cpupower MODE` in the kernel's shell sets it, and `/proc/cpupower` says what there is, with the real
speed of each CPU where it counts that (`MPERF` and `APERF`).

- **In a virtual machine nothing is changed**: the host decides, and many do not have the registers.
- **`nocpupower`** on the kernel's command line leaves everything as the firmware set it.
- **A register may not be there**, whatever CPUID said. `msr_read_try` and `msr_write_try` (`kernel/arch/x86_64/cpu/msr.asm`) then give
  false, and there is no panic: the handler of the general protection fault knows these two instructions.
- **The voltage** is the CPU's own business in all three. inos never sets one, nor a speed that the CPU does not list.

## Sleep

`suspend` in `kernel/core/suspend.c`. "Sleep" in the launcher, `shutdown -s`, `power_request(POWER_SLEEP)` and the kernel shell's
`suspend` all end there, through `reboot(RB_SLEEP)`, which needs `CAP_POWER`.

1. Every program stands still. Each stops on its way back to user mode, where it holds nothing; one that waits in the
   kernel stops when its wait is over. One that waits for a disk is given time for that.
2. What is not on the disks yet is written, in case the power goes.
3. The screen goes black. What is drawn meanwhile goes to the back buffer only.
4. The CPUs get their lowest speed and, where they use `mwait`, their deepest idle state that keeps the timer running.
5. A key, a mouse button, the power button or a byte on the serial port ends it, and means nothing else: that key is
   not typed, and the power button does not switch off. Then all this is undone in the opposite order.

If a program does not stop in 5 seconds the machine does not sleep, and `suspend` gives `EBUSY`.

This is "suspend to idle", as Linux calls it, and **not ACPI's S3**. In S3 the devices lose their power, so every driver
would have to start its device again, and the graphics card needs a driver of its own to give a picture at all. inos
has the firmware's framebuffer only. The price is power: memory, devices, the network and the screen's light stay on.

For programs:

- The clocks go on, so a timeout that passed is over at once afterwards. A connection may be gone, if the other end gave up.
- The kernel itself runs on: it answers pings, and TCP acknowledges what comes.
- There is no lock screen, so whoever wakes the machine has the desktop as it was.
- Closing a laptop's lid does nothing: that needs an interpreter for ACPI's AML.

## Tests

The self-test sleeps for 2 seconds next to `suspendtest`, whose two threads must both stand still. `test_sleep` in
`tests/hwtest.py` tries each way to fall asleep and to wake up. In QEMU by hand: log in, choose Sleep in the
launcher, and press a key.
