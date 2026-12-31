#pragma once

/* Where the parts of the kernel's own image begin and end, defined in linker.ld.
   Only their addresses matter. */
extern char kernel_start[], text_start[], text_end[];
extern char rodata_start[], rodata_end[], data_start[], kernel_end[];
