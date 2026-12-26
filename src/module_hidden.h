/* In front of every module (the Makefile's -include): all that it declares is
   near by, as in the kernel itself. Then the compiler reaches functions and
   data directly, and module.c needs no table of addresses (a GOT). */
#pragma GCC visibility push(hidden)
