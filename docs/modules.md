# Kernel modules

A module is kernel code in a file of its own, which joins the kernel while it
runs. The kernel takes it only if it is **signed** with the key that the kernel
was built with, and was built for **this very kernel**. There is no switch for
either, also not for root: whoever can put code in the kernel is above every
other rule that inos has.

```
module                      what is loaded
module load uuid            /lib/modules/uuid.ko; with a / in it: that file
cat /dev/uuid               3f0c1c1e-6b1b-4c57-9d3a-0a4be1b2a7c4
module unload uuid
```

`/etc/modules` names what is loaded at boot (not in recovery mode). `/proc/modules` is the
list, for programs: name, bytes, what it does. It does not say where a module is,
since that would tell programs where the kernel's code is (KASLR). The kernel's log
does, and says why a module was refused.

## Writing one

`modules/NAME.c` becomes `/lib/modules/NAME.ko`: `make` compiles, signs and
installs it. [`modules/uuid.c`](../modules/uuid.c) is a complete example.

```c
#include "module.h"
#include "print.h"

static int hello_init(void) {               /* 0, or -errno */
    kprintf("hello\n");
    return 0;
}

static void hello_exit(void) { }            /* undoes init */

MODULE("hello", "Says hello", hello_init, hello_exit);
```

- A module may call what [`kernel/module/kexports.c`](../kernel/module/kexports.c) lists. If it needs
  more, add a line there. The rest of the kernel stays private, so that it can change.
- `devfs_add` gives it a file in `/dev`. `devfs_remove` waits until nobody is in the
  device's calls, so it is safe to go after it.
- `driver_register` makes it a driver of a PCI device ([drivers.md](drivers.md)).
  `driver_unregister` returns when none of its code is in use.
- After `exit` nothing may use the module's code or data any more: no
  callback, timer, interrupt or thread. A module that cannot promise that has no `exit`
  (`NULL`), and stays until the machine is switched off.
- A module cannot use another one's functions, and is one `.c` file.

## What the kernel checks

`module_load` (`kernel/module/module.c`), in this order:

1. **Who asks.** It needs the capability `CAP_MODULES`
   ([security.md](security.md#capabilities)), which root has, but never an app with
   limits (`EPERM`). It also has to be allowed to read the file (`EACCES`).
2. **The signature** (`kernel/module/modsig.c`), over a copy in the kernel's own memory. Only that
   copy is used from here on, so changing the file meanwhile does nothing
   (`EKEYREJECTED`).
3. **The build.** `MODULE_ABI` is a hash of the kernel's headers, the compiler and its
   flags. A module that knows other structs than the kernel would corrupt memory,
   signed or not (`ENOEXEC`).
4. **The file.** It is signed, so what is wrong here is a mistake, but every number is
   checked before it is used, and only the relocations that our compiler makes
   are known (`ENOEXEC`).

Then the module is copied to its place, linked, and each part gets its rights: code can
be run and not written, constants (with `MODULE()` and tables of functions) can
only be read, data can be written and not run. It is never writable and executable
at once. The place is a random one in the half of the top 2 GiB
where the kernel is not, because code reaches at most 2 GiB far.

As with the kernel's own code, a module's code and constants cannot be written
through the direct map of all RAM either ([memory.md](memory.md)).

## The signature

A `.ko` is the compiler's ELF file, a signature, and a trailer of 16 bytes
(`struct modsig_trailer`). The signature is RSA-3072 with SHA-256 (PKCS #1
v1.5), over the ELF file and the trailer. `kernel/security/crypto/rsa.c` checks it by making the only
padding that is right and comparing all of it. `make unit` tests that with
OpenSSL's signatures, and with forged ones.

The private key is `keys/module.key`. `make` creates it the first time, for this
computer only, and it is never in git. The public half goes into the kernel
(`kernel/module/module_key.h`). So a kernel and a `root.img` from different computers do not
fit together: the modules are refused, and all else works.

`make KEYS=DIR` uses keys that are elsewhere, such as on a stick that is only plugged in
to build a release. The key has no password, because `make` has to use it.

If the key got out, delete it and build everything again: the new kernel refuses
all that the old key signed. There is one key and no list of revoked ones.

## Testing it

```
make run TESTS=1
module                      # uuid, from /etc/modules
cat /dev/uuid
run moduletest              # changed, unsigned, foreign and broken modules, and who may
```

`moduletest` is part of `make selftest`.
