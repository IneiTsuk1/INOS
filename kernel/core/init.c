#include "init.h"
#include "channel.h"
#include "inos/abi.h"
#include "log.h"
#include "manifest.h"
#include "thread.h"
#include "user.h"
#include "vfs.h"

#define PROGRAM  "/bin/init"
#define CHANNEL  "/display"         /* the session manager listens there (user/services/session.c) */
#define POWER_MS 20000              /* it gives each service a few seconds to end */

static int init_id;                 /* 0 if it was never started */

static bool init_running(void) {
    return init_id > 0 && thread_exists(init_id);
}

bool init_start(bool desktop) {
    struct vfs_node file;
    if (init_running() || !vfs_find(PROGRAM, &file) || file.is_directory) return false;
    /* No standard input, and what it prints goes to the console. */
    struct program_io io = { .env = "HOME=/root\nUSER=root\nPATH=/bin\n" };
    static const struct program_app no_app;      /* it may do everything */
    int id = user_run_program(file.name, &file, &no_app, desktop ? "desktop" : "", "/", &io);
    if (id < 0) return false;
    init_id = id;
    return true;
}

void init_power(bool restart) {
    if (!init_running()) return;
    thread_signal(init_id, restart ? SIGUSR1 : SIGUSR2);
    for (int waited = 0; waited < POWER_MS && init_running(); waited += 10) thread_sleep(10);
    klog(LOG_WARNING, "init", "it did not end everything in time: going on without it");
}

bool init_desktop_running(void) {
    return channel_listening(CHANNEL);
}

bool init_wait_desktop(int ms) {
    for (int waited = 0; waited < ms && init_running(); waited += 10) {
        if (init_desktop_running()) return true;
        thread_sleep(10);
    }
    return false;
}
