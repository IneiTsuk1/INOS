#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "vfs.h"
#include "inos/abi.h"

/* Users and permissions (item 71): who may read, change and run which
   files, by the Unix rules. A file has an owner (uid), a group (gid) and
   a mode: three sets of rwx bits, for the owner, the group, and everyone
   else; exactly one set applies to a given process. Root (user 0) may do
   anything, except run a file that has no x bit at all: that is CAP_FILES
   (caps.h), and root without it owns nothing, not even root's own files.

   The checks use the calling process's effective ids, which is right for
   system calls. Kernel threads, the kernel shell (the machine's root
   console) and the programs it starts run as root, so for them nothing
   changes: only a program that has called setuid (as /bin/login does)
   is held to the rules. */

#define PERM_READ    4
#define PERM_WRITE   2
#define PERM_EXEC    1               /* run a file; search (pass through) a directory */

/* Extra mode bits. */
#define PERM_SETUID  04000           /* run as the file's owner              */
#define PERM_SETGID  02000           /* run as the file's group              */
#define PERM_STICKY  01000           /* in a directory: only an entry's owner
                                        (or the directory's) may delete it */

/* May the calling process do `mask` (PERM_ bits) to `node`? */
bool perm_may(const struct vfs_node *node, int mask);

/* The same with its real ids, for access(). */
bool perm_may_real(const struct vfs_node *node, int mask);

/* May the caller do `mask` to something that is not a file, but has an owner,
   a group and a mode as one has (shared memory)? */
bool perm_may_ids(uint32_t uid, uint32_t gid, uint16_t mode, int mask);

/* Is the calling process the owner of `node`, or may it act as one
   (CAP_FILES)? (chmod, utime) */
bool perm_owns(const struct vfs_node *node);

/* The same for something else that user `uid` owns. */
bool perm_owns_id(uint32_t uid);

/* May the caller delete or rename `entry` in directory `dir`? Only the
   sticky bit adds a rule here; write and search permission on the
   directory are checked separately. */
bool perm_sticky_ok(const struct vfs_node *dir, const struct vfs_node *entry);

/* Has the calling process given up any of `what` (DENY_ bits, inos/abi.h)?
   The calls above count that in. */
bool perm_denied(uint32_t what);

/* Why a path could not be found: -ENOENT, or -ENOTDIR if a directory on
   the way is a file, or -EACCES if the caller may not look in there. */
int64_t path_error(const char *path);
