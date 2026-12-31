# Memory protection

What each page may be, whom it belongs to, and how the kernel's stacks are
kept apart. How memory is laid out and handed out:
[architecture.md](architecture.md#memory).

## What a page may be

| Region | Read | Write | Execute |
| --- | --- | --- | --- |
| Kernel code | yes | no | yes |
| Kernel constants | yes | no | no |
| Kernel data, heap, stacks, direct map | yes | yes | no |
| A program's code | yes | no | yes |
| A program's data, heap and stack | yes | yes | no |
| Shared memory, windows, the screen's picture | yes | only through a descriptor that may write | no |
| The time page | yes | no | no |

The table is `kernel/mm/virtual/mapping.c`. `vmm_map`, `vmm_map_user`, `vmm_map_user_huge`,
`vmm_protect_user` and `vmm_make_writable` ask it every time, whoever calls
them, and refuse what it does not allow. They return false, and the log says
`VMM: refused to map`. So these hold even if a caller has a bug:

- Nothing is writable and executable at once.
- Nothing is mapped outside the known regions, or over a stack's guard page.
- Programs get no page in the kernel's half, and in their own half only pages
  that are meant for programs (see below).

The direct map shows all of RAM, so also the kernel's code. Those pages are
read-only there too, and `CR0.WP` makes that count for the kernel itself.

**For programs.** `mmap` and `mprotect` answer `EACCES`. The rule is stricter
than one moment: memory that could be written never becomes executable later,
and code never becomes writable. Executable memory comes from files, with
`PROT_READ | PROT_EXEC` and `MAP_PRIVATE`. A program that makes machine code
while it runs (a JIT compiler) cannot work under this rule.

**A new region of kernel addresses** needs a line in `mapping_init`. Kernel
modules have a place that is only known later: `mapping_allow_modules`. Their code
and constants are read-only in the direct map too (`vmm_protect_module_page`), from
when they are linked until they are unloaded.

**What it does not cover.** Page tables are writable in the direct map, as they
must be for the kernel to change them. `vmm_user_pte` still gives out a pointer
to an entry, for the accessed and dirty bits and for swap.

## Whom a page belongs to

Each page of RAM has an owner, a kind of use (`enum page_owner`, `pmm.h`):
page tables, the kernel's heap, stacks, devices, programs, files, shared memory,
graphics and so on. `pmm_alloc_page_for` sets it, `pmm_set_owner` changes it,
and freeing the page ends it.

- `vmm_map_user` maps only pages of programs, files, shared memory and graphics.
  A page table or a page of the kernel's heap cannot end up in a program.
- A page also counts who else has it (`pmm_page_share`, `pmm_page_put`). The
  count has 32 bits; it had 16, and 65,536 mappings of one page would have
  brought it back to 0, and freed the page while it was in use.
- `pmm_free_page` refuses a page that someone still shares.

It costs 6 bytes for each page of 4 KiB.

## Kernel stacks

- Each has a guard page below it, which is never mapped (`kstack.c`): threads'
  stacks, main's (64 KiB, as the shell runs on it), the first of each CPU, and the
  four for double faults, NMIs, debug exceptions and machine checks.
- `-fstack-clash-protection` makes a function with a big frame touch each page
  of it in turn, so none can step over the guard page. `-Wframe-larger-than=4096`
  warns about big frames.
- A new stack is all zeros. Nothing is left of the thread that had it before, and
  `stacks` can tell how deep each has ever been.
- Each thread has its own canary, as before.

A thread that runs off its stack ends, if it holds no mutex; otherwise the
kernel stops. Before that, the exception goes to a stack of its own.

## The figures

`/proc/memory` is for programs: a line `NAME VALUE` for each fact.

- `total`, then a line for each owner, in kB. Together those are `total`.
- `stack-count`, `stack-size` and `stack-deepest`: how many kernel stacks there
  are, how big a thread's is, and the most that one ever used, in bytes.
- `refused-mappings`: how often the policy said no. Anything but 0 is a bug in
  the kernel (or `mappings test`).

System Monitor shows them on its page Performance, under Memory.

## Trying it

In the kernel's shell:

| Command | What it does |
| --- | --- |
| `mappings` | The table with its addresses, and a check of every page the kernel has mapped |
| `mappings test` | Tries what must be refused |
| `pmm owners` | What memory is used for |
| `pmm test` | Checks the owners and the counts |
| `stacks` | Every kernel stack, and how much of it was ever used |
| `overflow`, `overflow big` | A thread runs off its stack: by many calls, or with one big frame |
| `smash NAME` | A thread writes past an array |

`run mmaptest` tries the rules for programs. All of these are in the self-test.
