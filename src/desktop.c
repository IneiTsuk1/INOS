#include "desktop.h"
#include "channel.h"
#include "inos/abi.h"
#include "path.h"
#include "thread.h"
#include "user.h"
#include "vfs.h"

#define PROGRAM   "/bin/desktop"
#define CHANNEL   "/display"        /* where it listens (user/lib/display_protocol.h) */
#define START_MS  15000             /* it reads the wallpaper from the disk first */
#define STOP_MS   5000

static int server;                  /* its id, or 0 if it was never started */

bool desktop_running(void) {
    return server > 0 && thread_exists(server);
}

bool desktop_start(bool terminal) {
    struct vfs_node file;
    if (desktop_running() || !vfs_find(PROGRAM, &file) || file.is_directory) return false;
    /* No standard input, and what it prints goes to the console. */
    struct program_io io = { .env = "HOME=" HOME_DIR "\nUSER=root\nPATH=/bin\n" };
    int id = user_run_program(file.name, &file, terminal ? "terminal" : "", HOME_DIR, &io);
    if (id < 0) return false;
    server = id;
    for (int waited = 0; waited < START_MS && desktop_running(); waited += 10) {
        if (channel_listening(CHANNEL)) return true;
        thread_sleep(10);
    }
    if (desktop_running()) thread_kill_signal(server, SIGKILL);
    return false;
}

void desktop_stop(void) {
    if (!desktop_running()) return;
    thread_signal(server, SIGTERM);
    for (int waited = 0; waited < STOP_MS && desktop_running(); waited += 10) thread_sleep(10);
    if (desktop_running()) thread_kill_signal(server, SIGKILL);
}
