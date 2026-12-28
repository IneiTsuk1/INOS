/* Who may do what (perm.c, caps.c), and what an app's manifest allows
   (manifest.c). */
#include "unit.h"
#include "caps.h"
#include "manifest.h"
#include "perm.h"
#include "string.h"
#include "thread.h"

bool vfs_may_set_ids(const struct vfs_node *file) { return file->mount == NULL; }

static uint32_t denied(const char *text) { return manifest_denied(text, strlen(text)); }

TEST(manifest_permissions) {
    CHECK_INT(denied("id = a.b\npermissions = files network\n"), DENY_ALL & ~(DENY_READ | DENY_WRITE | DENY_NETWORK));
    CHECK_INT(denied("permissions=files-read"), DENY_ALL & ~DENY_READ);
    CHECK_INT(denied("  permissions\t = \tsound   programs\r\n"), DENY_ALL & ~(DENY_SOUND | DENY_PROGRAMS));
    CHECK_INT(denied("permissions = all"), 0);
    CHECK_INT(denied(""), DENY_ALL);
    CHECK_INT(denied("name = X\n"), DENY_ALL);
    CHECK_INT(denied("permissions ="), DENY_ALL);
    CHECK_INT(denied("# permissions = all\n"), DENY_ALL);
    CHECK_INT(denied("about = permissions = all\n"), DENY_ALL);
    CHECK_INT(denied("permissions = fly file allx xall ALL\n"), DENY_ALL);
    CHECK_INT(denied("permissions = all\npermissions = sound\n"), DENY_ALL & ~DENY_SOUND);
    CHECK_INT(denied("permissions all\n"), DENY_ALL);
    CHECK_INT(manifest_denied("permissions = files\0all", 23), DENY_ALL);     /* a '\0' ends nothing */
}

/* Any text at all: the sanitizers watch. */
TEST(manifest_random) {
    static const char some[] = "permissions = al\n#\t files\0=";
    char text[64];
    for (int i = 0; i < 20000; i++) {
        size_t n = unit_random() % sizeof(text);
        for (size_t j = 0; j < n; j++) text[j] = some[unit_random() % (sizeof(some) - 1)];
        CHECK((manifest_denied(text, n) & ~(uint32_t)DENY_ALL) == 0);
    }
}

TEST(app_folders) {
    CHECK_INT(manifest_folder("/apps/calculator/app.elf"), 16);
    CHECK_INT(manifest_folder("/apps/calculator/bin/help"), 16);
    CHECK_INT(manifest_folder("/home/guest/.apps/x/app.elf"), 19);
    CHECK_INT(manifest_folder("/apps/.new-1/x/app.elf"), 12);
    CHECK_INT(manifest_folder("/bin/sh"), 0);
    CHECK_INT(manifest_folder("/apps/file"), 0);
    CHECK_INT(manifest_folder("/apps"), 0);
    CHECK_INT(manifest_folder("/apps/"), 0);
    CHECK_INT(manifest_folder("/.apps"), 0);
    CHECK_INT(manifest_folder("/"), 0);
    CHECK_INT(manifest_folder("/home/apps/x/y"), 0);
    CHECK_INT(manifest_folder("/appsx/x/y"), 0);
    CHECK_INT(manifest_folder("/home/my.apps/x/y"), 0);
}

static struct thread *become(uint32_t uid, uint32_t dropped, uint32_t kept) {
    struct thread *me = thread_current();
    me->uid = me->euid = me->gid = me->egid = uid;
    me->caps_dropped = dropped;
    me->caps_kept = kept;
    me->denied = me->denied_at_exec = 0;
    return me;
}

TEST(capability_sets) {
    struct thread *me = become(0, 0, 0);
    CHECK_INT(caps_of(me), CAP_ALL);
    me->euid = 1000;                            /* for a moment */
    CHECK_INT(caps_of(me), 0);
    CHECK_INT(caps_as(me, me->uid), CAP_ALL);
    become(0, CAP_USERS, 0);
    CHECK(caps_have(CAP_FILES) && !caps_have(CAP_USERS) && !caps_have(CAP_FILES | CAP_USERS));
    become(1000, 0, CAP_NETWORK);
    CHECK_INT(caps_of(me), CAP_NETWORK);
    become(1000, CAP_NETWORK, CAP_NETWORK | CAP_POWER);
    CHECK_INT(caps_of(me), CAP_POWER);
    become(0, 0, 0);
    caps_deny(me, 0);
    CHECK_INT(caps_of(me), CAP_ALL);
    caps_deny(me, DENY_SOUND);
    CHECK_INT(caps_of(me), CAP_ALL & ~CAP_MANAGE);
    become(0, 0, 0);
}

TEST(set_user_id_programs) {
    struct vfs_node su = { .mode = 04755, .uid = 0, .gid = 0 };
    struct thread *me = become(1000, 0, 0);
    caps_new_program(me, &su, &(struct program_app){ 0 });
    CHECK_INT(me->euid, 0);
    CHECK_INT(me->uid, 1000);
    me = become(1000, CAP_POWER, 0);            /* it would be root with something missing */
    caps_new_program(me, &su, &(struct program_app){ 0 });
    CHECK_INT(me->euid, 1000);
    me = become(1000, 0, 0);
    caps_new_program(me, &su, &(struct program_app){ .denied = DENY_SOUND });      /* an app's limits come first */
    CHECK_INT(me->euid, 1000);
    CHECK_INT(me->denied, DENY_SOUND);
    me = become(1000, 0, 0);
    me->denied_at_exec = DENY_WRITE;
    caps_new_program(me, &su, &(struct program_app){ .denied = DENY_READ });
    CHECK_INT(me->denied, DENY_READ | DENY_WRITE);
    CHECK_INT(me->denied_at_exec, 0);
    become(0, 0, 0);
}

TEST(files_and_capabilities) {
    struct vfs_node shadow = { .mode = 0600 }, open = { .mode = 0644 }, tool = { .mode = 0700, .uid = 1000 };
    struct vfs_node home = { .mode = 0700, .uid = 1000, .is_directory = true };
    become(0, 0, 0);
    CHECK(perm_may(&shadow, PERM_READ | PERM_WRITE) && !perm_may(&shadow, PERM_EXEC) && perm_may(&tool, PERM_EXEC));
    CHECK(perm_may(&home, PERM_READ | PERM_WRITE | PERM_EXEC) && perm_owns(&tool));
    become(0, CAP_ALL, 0);                      /* root by name only: not even its own files */
    CHECK(!perm_may(&shadow, PERM_READ) && !perm_may(&shadow, PERM_WRITE) && !perm_owns(&shadow));
    CHECK(perm_may(&open, PERM_READ) && !perm_may(&open, PERM_WRITE) && !perm_may(&home, PERM_EXEC));
    CHECK(!perm_may_real(&shadow, PERM_READ));
    become(0, CAP_ALL & ~CAP_READ_FILES, 0);
    CHECK(perm_may(&shadow, PERM_READ) && !perm_may(&shadow, PERM_WRITE) && !perm_may(&open, PERM_READ | PERM_WRITE));
    CHECK(perm_may(&home, PERM_READ | PERM_EXEC) && !perm_may(&home, PERM_WRITE) && !perm_owns(&shadow));
    become(1000, 0, CAP_FILES);
    CHECK(perm_may(&shadow, PERM_READ | PERM_WRITE) && perm_owns(&shadow));
    become(1000, 0, 0);
    CHECK(!perm_may(&shadow, PERM_READ) && perm_may(&tool, PERM_EXEC) && perm_owns(&tool) && !perm_owns(&open));
    become(1000, 0, CAP_FILES)->denied = DENY_WRITE;        /* deny counts more */
    CHECK(perm_may(&shadow, PERM_READ) && !perm_may(&shadow, PERM_WRITE) && !perm_owns(&shadow));
    become(0, 0, 0);
}
