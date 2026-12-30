# The kernel's self-test. Booting with "selftest" on the kernel command
# line (make test, and the CI job) runs each line below in the shell,
# instead of waiting for the keyboard. A line passes if its exit status
# is 0; then QEMU ends with exit code 1 for a pass, 3 for a failure.

# The basics
echo The self-test is running
uptime
mem
cpus
cpuid | grep "NX: on"
cat /proc/cpuinfo | grep "SMAP: on"
protect off
cpuid | grep "SMAP: not used"
protect on
cpuid | grep "SMAP: on"
ps

# Manual pages: the text files in /man, and the short ones made from the table
man slabs | grep "slabs flush"
man heap | grep "heap leaks"
man uptime | grep "how long since"
run man shutdown | grep "shutdown -r"
run man no-such-command 2> /tmp/e.txt; grep "no manual page" /tmp/e.txt

# memset, memcpy and memmove must give the same bytes as a byte loop
bench check

# ext2: read, write, rename, remove
cat /home/welcome.txt | grep "home directory"
mkdir /tmp-selftest
save /tmp-selftest/a.txt first line
append /tmp-selftest/a.txt second line
cat /tmp-selftest/a.txt | grep second
mv /tmp-selftest/a.txt /tmp-selftest/b.txt
wc -l /tmp-selftest/b.txt | grep 2
rm -r /tmp-selftest

# FAT32
cat /fat/HELLO.TXT | grep FAT32
# FAT32 writing (the Makefile runs fsck.fat on the disk afterwards)
echo "written on FAT32" > /fat/new.txt
cat /fat/new.txt | grep "written on FAT32"
run fattest /fat
run fattest /home
cache drop
run fattest verify /fat

# Storage: block devices, mounts, tmpfs, /proc, unmounting
disk | grep ata1
mount | grep "/tmp  (tmpfs"
ls / | grep proc
save /tmp/t.txt kept in RAM
cat /tmp/t.txt | grep "in RAM"
run fattest /tmp
cat /proc/meminfo | grep MemFree
cat /proc/self/status | grep State
cat /proc/mounts | grep ext2
ls /proc | grep cpuinfo
mount tmpfs /mnt/scratch
save /mnt/scratch/x.txt gone after umount
umount /mnt/scratch
cat /mnt/scratch/x.txt 2> /tmp/e.txt; grep "no such file" /tmp/e.txt
mount ata1 /mnt/again 2> /tmp/e.txt; grep "mounted already" /tmp/e.txt
umount / 2> /tmp/e.txt; grep "in use" /tmp/e.txt

# The other disk drivers and partition tables: virtio-blk with MBR,
# AHCI with GPT, NVMe with none; each holds a small ext2 file system
disk | grep "vda1 "
disk | grep "sda1 "
disk | grep "nvme0 "
cat /mnt/vda1/hello.txt | grep "extra disk"
cat /mnt/sda1/hello.txt | grep "extra disk"
cat /mnt/nvme0/hello.txt | grep "extra disk"
save /mnt/vda1/new.txt written to virtio
save /mnt/sda1/new.txt written to AHCI
save /mnt/nvme0/new.txt written to NVMe
sync
cache drop
cat /mnt/vda1/new.txt | grep "to virtio"
cat /mnt/sda1/new.txt | grep "to AHCI"
cat /mnt/nvme0/new.txt | grep "to NVMe"
umount /mnt/nvme0
mount nvme0 /mnt/again
cat /mnt/again/new.txt | grep "to NVMe"
umount /mnt/again

# Requests are queued and finish by interrupt
disk | grep "vda " | grep "queue 32" | grep interrupts
disk | grep "sda " | grep "queue 32" | grep interrupts
disk | grep "nvme0 " | grep "queue 63" | grep interrupts

# Disks with 4 KiB sectors: NVMe with GPT and ext3, virtio-blk with FAT32
disk | grep "nvme1 " | grep "4096-byte sectors"
disk | grep "vdb " | grep "4096-byte sectors"
cat /mnt/nvme1p1/hello.txt | grep "extra disk"
cat /mnt/vdb/hello.txt | grep "extra disk"
run fattest /mnt/vdb
run fattest /mnt/nvme1p1

# Files written by several programs at once, and read back from the disk
run filestress /home
run filestress /fat
run filestress /mnt/nvme1p1
run filestress /mnt/vdb
run filestress /mnt/sda1 4
run filestress /tmp 8
cache drop
run filestress verify /home
run filestress verify /fat
run filestress verify /mnt/nvme1p1
run filestress verify /mnt/vdb
run filestress verify /mnt/sda1
rm -r /home/fstress

# A mapped file, and the same file read and written, are one
run mmaptest file /home
run mmaptest file /mnt/nvme1p1
run mmaptest file /mnt/vdb
run mmaptest copied /fat
run mmaptest copied /tmp

# A USB stick (xHCI, bulk-only SCSI) with an MBR and ext2: read, write,
# read back from the stick itself, unmount and mount again
usb | grep "usb0 on port"
disk | grep "usb0p1 "
cat /mnt/usb0p1/hello.txt | grep "extra disk"
save /mnt/usb0p1/new.txt written over USB
sync
cache drop
cat /mnt/usb0p1/new.txt | grep "over USB"
umount /mnt/usb0p1
mount usb0p1 /mnt/stick
cat /mnt/stick/new.txt | grep "over USB"
umount /mnt/stick

# Disk errors: a failed transfer is tried again (the cache is off, so
# the read goes to the disk); then three failures in a row fail the read.
# That is on a disk of its own: on ata0, logd could get one of the three.
cache off
disk fail ata0 2
cat /home/welcome.txt | grep "home directory"
disk | grep "retries 2  failed 0"
disk fail ata0 0
disk fail sda 3
cat /mnt/sda1/hello.txt 2> /tmp/e.txt; disk | grep "retries 2  failed 1"
disk fail sda 0
cache on

# A big file written and read in 4 KiB pieces, every byte checked
run diskbench /tmp 1
run diskbench /fat 1

# Write-back: changes wait in the cache, and sync puts them on the disk. The log
# service stops for it: it writes each second, also just after the sync.
service stop log
save /wb-test.txt written back later
cache | grep "write-back"
sync
cache | grep "0 blocks waiting"
service start log
cache drop
cat /wb-test.txt | grep "written back later"
cache writeback off
save /wt-test.txt written through
cache | grep "write-through"
cache writeback on
rm /wb-test.txt
rm /wt-test.txt

# The block cache: what was written must read back the same, from the
# cache, from the disk after the cache is emptied, and with it off
save /cache-test.txt written through the cache
cat /cache-test.txt | grep "written through"
cache drop
cat /cache-test.txt | grep "written through"
cache off
cat /cache-test.txt | grep "written through"
cache on
rm /cache-test.txt
cache

# DMA: the disk must be using it, and writes and reads by PIO and DMA
# must agree (with the cache off, so every read goes to the disk)
dma | grep "Disk transfers: DMA"
cache off
dma off
save /dma-test.txt written by PIO
dma on
cat /dma-test.txt | grep "written by PIO"
append /dma-test.txt written by DMA
dma off
cat /dma-test.txt | grep "written by DMA"
dma on
cache on
rm /dma-test.txt

# User programs
run hello | grep Goodbye
run upper < /home/welcome.txt | grep "HOME DIRECTORY"
run sysbench | grep "times as fast"
run sysbench | grep "faster than the system call"
run pipebench

# Processes, pipes and file calls; the C library; signals
run proctest
run libctest
run libctest bench
run sigtest
run debugtest
run mmaptest
swapon /swapfile 16
run mmaptest swap
swapon | grep "read back"
# The same for programs with threads: their pages go out, and they make room
run threadtest swap
time run hello | grep "program ended"
pstree | grep "Kernel threads"
# POSIX calls through the C library: fork, execve, waitpid, mprotect, signals ...
run posixtest
# Channels, pipes, signals, shared memory and init's requests, by many programs
# and threads at once
run ipcstress 8
# Everything at once: programs, pipes, signals, memory, threads and files, and
# no memory lost afterwards (make stress runs it for a minute)
run stress 10
# Calls that start again after a signal, eventfd, semaphores and Unix sockets
run ipctest
# Threads in programs: pthreads, futexes, and what ends them all
run threadtest
# Floating point in programs: each thread has its own x87, SSE and AVX registers
run fputest
# The C library: stdio FILEs, printf's floating point, strtod, maths, popen
run stdiotest
# The user-space shell and the tools in /bin, through real pipes
run sh /tests/shtest.sh
# The kernel shell's pipes of programs run at once: head ends after three
# lines and seq, which would count for ever, gets SIGPIPE
run seq 1 1000000000 | run head -n 3
run seq 1 100 | run grep 5 | run wc -l
# So do built-in commands, alone or among programs: seq ends once head has its
# lines, and ping, which would take 100 seconds, soon after its third line
run seq 1 1000000000 | head -n 3
run seq 1 1000000000 | cat | grep 99 | run head -n 2 | grep 199
ping 127.0.0.1 100 | head -n 3 | grep "seq=2"
# A command that reads no input lets go of the pipe at once
run seq 1 1000000000 | echo done | grep done
# More than a pipe holds (1.3 MB), through built-ins, programs and a file
run seq 1 200000 | cat | grep 1 | run cat | cat -n | tail -n 1 | grep "140951  199999"
run seq 1 200000 | tail -n 2 > /tmp/tail.txt
wc /tmp/tail.txt | grep "2       2      14"
run upper < /home/welcome.txt | cat | grep "HOME DIRECTORY"
find / | wc -l
find /bin | run tee /tmp/bin.txt | grep "/bin/sh"
cat /tmp/bin.txt | grep "/bin/sh"
# Redirects and time inside a pipeline; cd still counts for the shell
run seq 5 | cat > /tmp/five.txt | wc -l | grep 0
wc -l < /tmp/five.txt | grep 5
time run seq 5 | grep "program ended"
cd /tmp | cat
pwd | grep /tmp
cd
# Shared libraries and dlopen; Lua 5.4, which uses them
run dltest
run lua /tests/luatest.lua
# Security (items 71 to 75). Users and permissions: what the guest user may
# not do, and login, su and passwd
run permtest
# Capabilities: root's power in parts, and an app's limits, whoever starts it
run captest
run caps list | grep "init"
run caps run -l none cat /etc/shadow 2> /tmp/e.txt; grep "denied" /tmp/e.txt
# The system log: who may write and read what, and the files logd keeps (docs/logging.md)
run logtest
run logs -t acpi -n 1 > /tmp/l.txt; run wc -l /tmp/l.txt | grep "1 "
run logs write -t shell The self-test was here
run logs -p logs -t shell | grep "self-test was here"
run logs -l nonsense 2> /tmp/e.txt; grep "LEVEL: debug" /tmp/e.txt
# Apps: what a program gives up with deny, manifests and packages (docs/apps.md)
run apptest
service | grep "apps       boot     done"
run app list | grep "Text Editor"
run app run calculator 2*(3+4)^2-sqrt(16)/8 | grep 97.5
run app run calculator 0.1+0.2 | run wc -c | grep 4
run app info /packages/mines.app | grep "Nothing special"
run app run calculator 1/0 2> /tmp/e.txt; grep "divided by 0" /tmp/e.txt
cat /proc/tasks | grep init
cat /proc/stat | grep "cpu0 idle"
run app pack /apps/texteditor /tmp/t.app
tar -tf /tmp/t.app | grep "texteditor/manifest"
rm /tmp/t.app
# Stack canaries in programs catch a buffer overrun
run ssptest
# The kernel is at a random address (KASLR), and the exploit demo's buggy
# calls are only in a DEMO_BUGS=1 kernel
aslr | grep "above where it was linked"
run exploit read 2> /tmp/e.txt; grep "no demo bugs" /tmp/e.txt
# Every crossing from a program into the kernel: hostile pointers, paths, offsets
# and ranges, and threads that race each other (docs/syscall-audit.md)
run calltest
run seq 1 20000 > /tmp/n.txt
run calltest stdin 108894 < /tmp/n.txt
rm /tmp/n.txt
# Random system calls as the user nobody: no crash, no hang, no leak
run fuzz 10
syscalls | grep fork
# Programs load page by page: time spawning both ways
loader eager
run spawnbench
loader lazy
run spawnbench

# The profiler: sample while a program and the disk are busy
prof start; run sysbench; bench disk; prof stop
prof | grep "samples at"

# The kernel heap: misuse made on purpose is found, and there was no other
heap
heap test
heap check
heap | grep "Heap errors found: 0"

# kmalloc's slab caches: churn, then check memory still copies right
bench alloc | grep "all memory back"
bench pages | grep "exact size"
pmm | grep "in the CPUs"
# Every page has one owner, and is not freed while someone still has it
pmm test
pmm owners
# The mapping policy (docs/memory.md): every kernel page keeps to it, and the
# functions that map pages refuse what it does not allow
mappings test
cat /proc/memory | grep "stack-count"
stacks
# Kernel stacks: running off one ends the thread and nothing else, also with a
# frame bigger than the guard page; so does writing past an array on one
overflow
overflow big | grep "ended at the guard page"
smash aaaaaaaaaaaaaaaaaaaaaaaaaaaa | grep "Copying 29 bytes"
mappings check
slabs flush
slabs | grep "returned"
bench check

# The scheduler: priorities, top, and stopping programs by name
start spin 10
start spin
sleep 1
nice -3 spin | grep "now at nice -3"
top 1 | grep spin
killall spin
sleep 1
ps
# What each CPU does, classes, reservations, limits, and priority inheritance
sched | grep "Context switches"
cat /proc/stat | grep "cpu0 switches"
run schedtest
inversion
start spin
sleep 1
sched reserve 30 100 spin
sched | grep "Reserved: "
sched reserve 90 100 spin 2> /tmp/e.txt; grep "left to promise" /tmp/e.txt
cpulimit 50 spin
sched idle spin
sched idle irqbalance 2> /tmp/e.txt; grep "cannot be idle" /tmp/e.txt
killall spin

# Tickless idle: with nothing to run, idle CPUs stop their timers (not the
# one that runs this: with one CPU there is none to see)
# Look first, while nothing else runs: a pipeline would keep other CPUs busy.
# CPUs 0 and 1 always tick, for the watchdog. So this must run on one of them,
# or only one CPU is left that can stop, and it may be busy just then.
sleep 1
taskset 0 main
cpus > /tmp/cpus.txt
run sh /tests/onecpu.sh || taskset 0-3 main
run sh /tests/onecpu.sh || cat /tmp/cpus.txt | grep "(stopped)"

# The lockup watchdog: a CPU with interrupts off for 1.5 s is reported (by
# another one)
run sh /tests/onecpu.sh || watchdog test
locks | grep "pmm zone"
balance | grep "balancer is on"
syscalls | grep "interrupts on"

# Drivers and hardware: the framebuffer is write-combining, the clocks
# were measured against the HPET, the serial port's receive interrupt
# works (loopback), the ACPI power button is armed, the USB keyboard and
# mouse were found, and the sound card plays WAV files (make test checks
# what came out of QEMU's audio afterwards)
gfx info | grep write-combining
# A graphics card has the picture while a program has the screen (docs/graphics.md)
gfx info | grep "Graphics card: virtio-gpu, off"
drivers | grep "virtio-gpu: 0 strikes"
drivers known | grep "virtio-gpu (display): 1 device"
clocks | grep "Measured against: HPET"
clocks test
serial test
acpi | grep "power button"
# How fast the CPUs run is the host's business in a virtual machine; and
# registers that no CPU has, which must not take the kernel down
cat /proc/cpupower | grep "a virtual machine"
cpupower fastest 2> /tmp/e.txt; grep "Usage: cpupower" /tmp/e.txt
cpupower test
# The machine sleeps for 2 seconds, and a program's two threads with it
start suspendtest 4 /tmp/suspended
sleep 1
suspend 2
sleep 3
grep "slept once" /tmp/suspended
suspend never 2> /tmp/e.txt; grep "Usage: suspend" /tmp/e.txt
run logs -t power -n 1 | grep "Slept for 2 seconds, until the time was up"
# What drivers count about their devices: these do nothing wrong
drivers | grep "virtio-blk: 0 strikes"
drivers | grep "xhci: 0 strikes"
drivers | grep "e1000e: 0 strikes"
drivers known | grep "nvme (disk): 2 devices, needs registers dma interrupts"
drivers known | grep "ata (disk): 1 device, needs ports dma"
iommu
# A card that tries to reach what is not for it (make IOMMU=1 selftest)
iommu test | grep "as it should be"
usb | grep "keyboard on port"
usb | grep "mouse on port"
ls /dev | grep audio
run play /sounds/tone.wav
run play /sounds/mono.wav
run play /sounds/tone.wav
sound | grep "volume 100"
# /dev/audio takes a WAV file too
run cp /sounds/mono.wav /dev/audio
sleep 1
sound | grep "1 WAV files"
# Streams of sound: two at once, recording, and what an app may not
run audiotest
# Which devices there are, and what the library says about the machine
run devicetest
run devices | grep "microphone  sound0"
run record 0.2 /tmp/r.wav
run play /tmp/r.wav | grep "44100 Hz, mono, 0.20 s"
run sh /tests/volume.sh > /tmp/volume.txt; grep refused /tmp/volume.txt
grep 40 /tmp/volume.txt
sound | grep "volume 40"
cat /proc/net | grep "Address: 10.0.2.15"
run play /home/welcome.txt > /tmp/e.txt; grep "not a WAV" /tmp/e.txt

# What a display server in user space needs (docs/gui.md): channels that
# carry open files, and the screen, keyboard and mouse for one program
run displaytest
drivers | grep "virtio-gpu: 0 strikes"

# Pseudo-terminals, and /bin/sh editing lines on one: what a terminal
# window is built on
run ptytest

# UTF-8, the smooth font (also with damaged font files) and themes
run texttest

# The desktop, a program (/bin/desktop): programs' windows share their
# pixels with it (wintest checks it from inside, and tries to break it),
# and windows can be resized, minimised, raised and moved; gfx stats counts
# its frames. init and the session manager run it (docs/session.md); this
# shell may start it as root without a password
service | grep "session    desktop  stopped"
service start nosuch 2> /tmp/e.txt; grep "no service nosuch" /tmp/e.txt
service start httpd
service start httpd 2> /tmp/e.txt; grep "runs already" /tmp/e.txt
service | grep "httpd      manual   running, process"
# It gave up root: user nobody, no capability, never any, and all rights but the network
cat /proc/caps | grep "65534 0 0 7b httpd"
service stop httpd
service | grep "httpd      manual   stopped"
run init 2> /tmp/e.txt; grep "it runs already" /tmp/e.txt
# What a service needs starts before it, and stops after it (docs/session.md)
run servicetest
service nosuch 2> /tmp/e.txt; grep "service reload" /tmp/e.txt
run desktop 2> /tmp/e.txt; grep "the session manager starts this" /tmp/e.txt
desktop root
start clock
start terminal
run apptest desktop
sleep 1
windows | grep "Terminal: at"
windows | grep "Clock: at"
service | grep "session    desktop  running"
run wintest
# Many programs that keep the desktop busy, or send it nonsense, at once
run winstress 8
run apitest
run displaytest serve 1 > /tmp/e.txt; grep "cannot take the display" /tmp/e.txt
start wintest serve 12
sleep 1
windows | grep "wintest: at"
windows resize wintest 320 200
sleep 1
windows | grep "320 x 200 pixels, resizable"
windows minimise wintest
windows | grep "minimised"
windows restore wintest
windows | grep "wintest: at"
windows maximise wintest
sleep 1
windows | grep "wintest: at 0,28"
windows | grep "resizable, maximised"
windows restore wintest
sleep 1
windows | grep "320 x 200 pixels, resizable"
windows workspace 2 wintest
windows | grep "workspace 2"
windows raise wintest
windows workspace 1
windows workspace 9 2> /tmp/e.txt; grep "Invalid" /tmp/e.txt
windows maximise Clock 2> /tmp/e.txt; grep "cannot be resized" /tmp/e.txt
windows resize Terminal 640 320
sleep 1
windows | grep "640 x 320"
windows move Terminal 60 80
windows | grep "Terminal: at 60,80"
windows raise Terminal
gfx stats | grep "frames in the last second"
windows resize nosuch 10 10 2> /tmp/e.txt; grep "no window" /tmp/e.txt
desktop
service | grep "session    desktop  stopped"
sleep 1

# tar
tar -cf /selftest.tar /home
tar -tf /selftest.tar | grep welcome.txt
rm /selftest.tar

# Network (QEMU's user network answers on 10.0.2.2)
ping 10.0.2.2 2

run ping 10.0.2.2 1 > /tmp/p.txt; grep "1 sent, 1 received" /tmp/p.txt
cat /proc/netcard | grep "Link:     up"
# The loopback interface, IPv6, and the socket calls (over loopback)
ping 127.0.0.1 1
ping ::1 1
ping fec0::2 1
cat /proc/neighbours | grep "10.0.2.2"
run nettest
# Random numbers good enough for keys, and https with servers that do not speak it
random | grep "Random numbers: strong"
run tlstest
# TCP on a line that loses and reorders packets: every byte still arrives
badline 3 3
run nettest bulk 1
badline
# A fixed address, and back to DHCP
ifconfig 10.0.2.77 255.255.255.0 10.0.2.2 10.0.2.3
cat /proc/net | grep "Address: 10.0.2.77"
ping 10.0.2.2 1
run ifconfig dhcp
cat /proc/net | grep "Address: 10.0.2.15"
dhcp renew
# The web server, with many connections that stay open, and with new ones
service start httpd
run httpload -c 24 -t 2 localhost 80 /index.html
run httpload -c 8 -t 2 -1 ::1 80 /status
run get localhost 80 /index.html > /tmp/h.txt; grep "Hello from" /tmp/h.txt
service stop httpd
# Signed packages, catalogues, and upgrades that are cut off (docs/packages.md)
run packagetest
cat /proc/volumes | grep "mount ata0 ext2"
run mount > /tmp/p.txt; grep "/tmp  (tmpfs on tmpfs)" /tmp/p.txt
cat /proc/cmdline | grep selftest
run umount /nosuch 2> /tmp/e.txt; grep "nothing is mounted there" /tmp/e.txt
# Whose the disks are, and that nobody writes on one in use (docs/storage.md)
cat /proc/volumes | grep "holds ata0 ext3 inos"
run mount -r nvme0 /mnt/again
cat /mnt/again/new.txt | grep "to NVMe"
save /mnt/again/no.txt no 2> /tmp/e.txt; grep "Could not create" /tmp/e.txt
umount /mnt/again
run mount nvme0 /mnt/nvme0
save /mnt/nvme0/yes.txt it can be changed; cat /mnt/nvme0/yes.txt | grep "can be changed"
run mkfs -y ata0 2> /tmp/e.txt; grep "in use" /tmp/e.txt
run cryptdisk format -y ata0 2> /tmp/e.txt; grep "in use" /tmp/e.txt
run cryptdisk open nvme0 2> /tmp/e.txt; grep "nvme0: it is in use" /tmp/e.txt
run admintest
# Kernel modules: /etc/modules loaded one, and only signed ones load
cat /proc/modules | grep "uuid "
module | grep "Random UUIDs"
cat /dev/uuid
mappings | grep "kernel modules"
pmm owners | grep modules
mappings check
module unload uuid
pmm owners | grep " 0 KiB  modules"
module load /tests/modules/otherkey.ko 2> /tmp/e.txt; grep "no good signature" /tmp/e.txt
run moduletest
# A driver in a module: it takes the second edu card, and gives all of it back
drivers known | grep "1234:11e8  no driver"
module load /tests/modules/edudriver.ko
drivers | grep "edudriver: 0 strikes; 8 KiB for DMA; 1 interrupt"
drivers known | grep "edudriver (other): 1 device"
module unload edudriver
drivers known | grep "1234:11e8  no driver"

# Speed: memory copies and disk reads, cold and warm cache
bench
