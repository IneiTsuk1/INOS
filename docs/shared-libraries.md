# Shared libraries

A program can keep its libraries in files of their own, and open more while it runs.
`/lib/libinos.so` is the C library in that form, and `/bin/lua` uses it: Lua's `require`
loads modules that are written in C.

## Which programs use them

Most do not. The tools, the desktop and the apps have the library inside them, as before, and
that stays the default:

- They start without any other file, also when `/lib` is damaged.
- An app with limits need not be allowed to open anything in `/lib`.
- A new library cannot break a program that was tested with the old one.

Use shared libraries for a program that loads parts of itself while it runs. To make
`user/commands/NAME.c` one, add NAME to `DYNAMIC_PROGRAMS` in `mk/programs.mk`.

## In a program

```c
#include <dlfcn.h>

void *plugin = dlopen("/lib/plugins/blur.so", RTLD_NOW);
if (plugin == NULL) return complain(dlerror());
void (*blur)(struct picture *) = dlsym(plugin, "blur");
```

| | |
| --- | --- |
| `dlopen(path, flags)` | `RTLD_NOW` or `RTLD_LAZY` (the same here), with `RTLD_GLOBAL` if later libraries may use its symbols, and `RTLD_NOLOAD` to ask only. `NULL` is the program itself |
| `dlsym(handle, name)` | Looks in the library, then in those that it needs. `RTLD_DEFAULT` and `RTLD_NEXT` work too |
| `dlclose(handle)` | The library stays in memory until the program ends. So a pointer into it, or a function given to `atexit`, stays good |
| `dlerror()` | What went wrong, in words |

A name with a `/` is a path. Any other is looked for in the folders of `LD_LIBRARY_PATH`, then
in those that the library which needs it names (`DT_RUNPATH`, also with `$ORIGIN`), then in `/lib`.

To build a library, compile with `$(SHARED_CFLAGS)` and link with `$(SHARED_LD) -shared`.
`tests/shared/first.c` needs `second.c`; `mk/programs.mk` has their rules.

### A module for Lua

`user/lua/NAME.c` becomes `/lib/lua/NAME.so`, which `require "NAME"` finds. It has one function,
`luaopen_NAME`. `user/lua/sys.c` is the example, and useful by itself:

```lua
local sys = require "sys"
local start = sys.now()
sys.sleep(0.5)
print(sys.pid(), sys.uname(), sys.now() - start)
```

## How a program starts

1. The kernel (`kernel/process/elf.c`) sees that the file names a dynamic linker (`PT_INTERP`), and maps
   both: the program from 4 MiB up, `/lib/ld-inos.so` from 160 MiB up, each at a random page.
   It starts the dynamic linker. Whoever starts the program must be allowed to run that file
   too.
2. The kernel tells it where things are in the *auxiliary vector*, after the environment on the
   stack (`AT_PHDR`, `AT_ENTRY`, `AT_BASE` ... in `abi.h`). Every program gets one.
3. The dynamic linker (`user/ld/`) relocates itself, maps the libraries that are needed, and
   what they need, and fills in all addresses. Nothing is left for the first call of a
   function. Then it makes the tables of addresses read-only.
4. It sets the stack canary and jumps to the program's `_start` (`user/start_dynamic.c`).
5. `__libc_start` runs the constructors, once the library is ready for them: those of what a
   library needs before its own. `exit` runs the destructors in the opposite order.

| File | |
| --- | --- |
| `user/ld/load.c` | Finds files, checks and maps them |
| `user/ld/link.c` | Symbols, relocations, constructors |
| `user/ld/main.c` | The start, and `dlopen` and its friends |

A library's code and constants come from the block cache, as those of programs do, so they
are in RAM once, however many programs use them.

A name is looked for in the program first, then in its libraries in the order in which they were
needed, and last in the library that `dlopen` loads and in what that needs. Calls inside
`libinos.so` go straight to its own functions (`-Bsymbolic-functions`).

`libinos.so` offers what the headers in `user/lib` declare. What only its own files share is in
`stdio_impl.h` and `ui_internal.h`, which make those names hidden: a program cannot link with
them. Do the same in a header of that kind.

## Safety

- No memory is writable and executable, and the kernel refuses a library that asks for it.
- A set-user-id program (`AT_SECURE`) ignores `LD_LIBRARY_PATH` and `$ORIGIN`: who starts it must
  not choose its code.
- A library's headers are checked before it is mapped. What its code does is not: it can do all
  that the program can.
- If something is missing, the program does not start: it says which library or symbol, and
  ends with 127.

## Limits

- No `__thread` variables in a program with shared libraries, or in a library.
- No lazy binding, no `COPY` relocations (compile with `-fPIE` or `-fPIC`, as the Makefile does),
  no `LD_PRELOAD`, and only the `DT_GNU_HASH` form of symbol tables (`--hash-style=gnu`).
- Libraries have no versions. `libinos.so` is built together with the programs that use it.
- `/bin/debug` knows the functions of libraries in `/lib`, not of those elsewhere.

## Tests

`run dltest` is itself such a program. It checks symbols, constructors, errors, broken files,
threads, `LD_LIBRARY_PATH` with and without set-user-id, and wrong names for the dynamic linker.
`run lua /tests/luatest.lua` loads a module with `require`.
