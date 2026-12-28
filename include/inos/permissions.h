/* The permissions that an app's manifest can ask for, and what each one
   lets it keep (DENY_ bits, abi.h). The kernel, which enforces them, and the
   library, which shows them, both read this list, so they cannot disagree. */
#pragma once
#include "inos/abi.h"

/* PERMISSION(name in a manifest, what it allows, the same in words) */
#define APP_PERMISSIONS(PERMISSION)                                                            \
    PERMISSION("files-read", DENY_READ,              "Read all your files")                    \
    PERMISSION("files",      DENY_READ | DENY_WRITE, "Read, change and delete all your files") \
    PERMISSION("network",    DENY_NETWORK,           "Use the network")                        \
    PERMISSION("sound",      DENY_SOUND,             "Play sound")                             \
    PERMISSION("microphone", DENY_MICROPHONE,        "Record sound")                           \
    PERMISSION("programs",   DENY_PROGRAMS,          "Start other programs")                   \
    PERMISSION("processes",  DENY_PROCESSES,         "End and slow down other programs")       \
    PERMISSION("all",        DENY_ALL,               "Everything that you may do")

#define APPS_DIR      "/apps"       /* everyone's apps: a folder for each        */
#define APPS_OWN_DIR  ".apps"       /* the same, in a user's home directory      */
#define MANIFEST_NAME "manifest"
#define MANIFEST_MAX  4096          /* bytes in a manifest                       */
