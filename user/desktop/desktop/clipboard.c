/* The clipboard: text that a program copied, kept here so that it can be
   pasted when that program has ended. It ends with the desktop, so the
   next user never sees it.

   Only the program whose window has the keys may put something in it or
   look at it (clients.c checks that): one in the background cannot watch
   for passwords. */
#include "desktop.h"

static int clip = -1;             /* our copy, open for reading only; -1: nothing copied */
static int length;
static bool is_cut;               /* files to move: whoever pastes them is told */

/* A copy of what a program sent, which could change its own later. The copy
   can only be read: or one program could change what another gets. */
int copy_text(int fd, int bytes) {
    static int made;
    struct stat st;
    if (fd < 0 || bytes < 1 || bytes > CLIPBOARD_MAX) return -1;
    int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || !(seals & F_SEAL_SHRINK) || fstat(fd, &st) < 0 || st.st_size < bytes) return -1;
    char name[32];
    snprintf(name, sizeof(name), "/desktop-%d-%d", (int)getpid(), made++);
    int ours = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (ours < 0) return -1;
    int shared = shm_open(name, O_RDONLY, 0);
    shm_unlink(name);
    void *to = MAP_FAILED, *from = mmap(NULL, (size_t)bytes, PROT_READ, MAP_SHARED, fd, 0);
    if (shared >= 0 && ftruncate(ours, bytes) == 0 && fcntl(ours, F_ADD_SEALS, F_SEAL_SHRINK) == 0) {
        to = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, ours, 0);
    }
    bool ok = to != MAP_FAILED && from != MAP_FAILED;
    if (ok) memcpy(to, from, (size_t)bytes);
    if (to != MAP_FAILED) munmap(to, (size_t)bytes);
    if (from != MAP_FAILED) munmap(from, (size_t)bytes);
    close(ours);
    if (!ok) {
        if (shared >= 0) close(shared);
        return -1;
    }
    return shared;
}

bool clipboard_put(int fd, int bytes, bool cut) {
    int copy = copy_text(fd, bytes);
    if (copy < 0) return false;
    if (clip >= 0) close(clip);
    clip = copy;
    length = bytes;
    is_cut = cut;
    return true;
}

int clipboard_get(int *bytes, int *cut) {
    *cut = clip >= 0 && is_cut;
    *bytes = clip >= 0 ? length : 0;
    return clip;
}
