#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "inos/abi.h"

/* Capabilities (CAP_ bits, inos/abi.h): what root may do, taken apart. No
   part of the kernel asks whether a program is root; it asks for the one
   capability that the action needs.

   A process keeps two sets, both empty at first:
     caps_dropped  gone for good, for it and for all that it starts
     caps_kept     what it still has when it is not root (CAPS_KEEP)
   and what it has now follows from those and its effective user:
     root           everything but caps_dropped
     anyone else    caps_kept, but caps_dropped
   So root has all of them until it says otherwise, a set-user-id root program
   gets them and gives them up as it changes its user, and nobody has to clear
   anything on the way. */

struct thread;
struct vfs_node;
struct program_app;

/* What process `p` has now, and what it would have as user `uid`. */
uint32_t caps_of(const struct thread *p);
uint32_t caps_as(const struct thread *p, uint32_t uid);

/* The most that it can ever have. */
uint32_t caps_limit_of(const struct thread *p);

/* Does the calling process have all of `caps`? Kernel threads and the
   kernel's own shell do. */
bool caps_have(uint32_t caps);

/* Give up rights for good (DENY_ bits). Whoever gives up any no longer
   manages the machine either: the CAP_MANAGE ones go too. */
void caps_deny(struct thread *p, uint32_t denied);

/* A child starts with its parent's user, group and rights, and is of its app. */
void caps_inherit(const struct thread *parent, struct thread *child);

/* Will the program in `file` have other rights than who starts it? It gets
   AT_SECURE then: it must not believe what its environment says. */
bool caps_secure_start(const struct thread *t, const struct vfs_node *file);

/* `t` becomes the program in `file`: what was to be given up now goes, with
   what its app may not do (manifest.h), and only then does a set-user-id
   file count. */
void caps_new_program(struct thread *t, const struct vfs_node *file, const struct program_app *app);
