#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "module_abi.h"

/* Kernel modules (docs/modules.md): code that joins the running kernel, from
   a file such as /lib/modules/uuid.ko. The kernel only takes one that is
   signed with the key it was built with (modsig.h), and that was compiled
   against the same headers with the same flags (MODULE_ABI). There is no
   switch for either.

   A module's source is modules/NAME.c. It includes this file, calls what
   kexports.c lists, and says once what it is:

       MODULE("uuid", "What it does", uuid_init, uuid_exit);

   init returns 0, or -errno and has then undone what it did. exit undoes
   init: when it returns, nothing may use the module's code or data any more.
   A module without one (NULL) stays until the machine is switched off.
   Neither may load or unload a module. */

#define MODULE_NAME_MAX 32
#define MODULE_ABI_SIZE 24

struct module_info {
    char abi[MODULE_ABI_SIZE];          /* first: the kernel looks at it before it believes the rest */
    char name[MODULE_NAME_MAX];
    char about[80];
    int (*init)(void);
    void (*exit)(void);
};

#define MODULE_FOR(abi, name, about, init, exit) \
    static const struct module_info module_info \
        __attribute__((section(".module_info"), used, aligned(8))) = { abi, name, about, init, exit }
#define MODULE(name, about, init, exit) MODULE_FOR(MODULE_ABI, name, about, init, exit)

/* Load the module in the file `path`: 0 or -errno. -EKEYREJECTED: no good
   signature. -ENOEXEC: signed, but not for this kernel. -EEXIST: a module
   of that name is there. Or what its init returned. The kernel's log says more. */
int64_t module_load(const char *path);

/* Take the module called `name` out: 0, -ENOENT, or -EBUSY if it has to stay. */
int64_t module_unload(const char *name);

/* Load the modules that /etc/modules names, one a line, from /lib/modules. */
void module_load_boot(void);

/* Print the modules, one a line: NAME BYTES ABOUT (/proc/modules). Not where
   they are: programs may not know where the kernel's code is. */
void module_list(void);

/* What modules may call, by name (kexports.c). 0: nothing of that name. */
uint64_t kexport_find(const char *name);
