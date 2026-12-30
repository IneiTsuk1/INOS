/* Lay out a user program. Programs are position independent (PIE): linked
   at 0, the kernel loads them at a random base from 4 MiB up (ASLR), and
   _start (start.c) applies the relocations listed in .rela.dyn first.
   Each part is on its own pages, so the kernel can give each the right
   permissions. */
ENTRY(_start)

PHDRS
{
    text    PT_LOAD FLAGS(5);   /* read + execute */
    rodata  PT_LOAD FLAGS(4);   /* read only      */
    data    PT_LOAD FLAGS(6);   /* read + write   */
    dynamic PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
    . = 0;
    __image_start = .;
    .text : { *(.text .text.*) } :text

    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) } :rodata
    .rela.dyn : { *(.rela.*) } :rodata
    .dynsym : { *(.dynsym) } :rodata
    .dynstr : { *(.dynstr) } :rodata
    .hash : { *(.hash) } :rodata
    .gnu.hash : { *(.gnu.hash) } :rodata

    . = ALIGN(4096);
    /* Pointers the relocations fix up live here, in writable pages. */
    .data : { *(.data .data.*) } :data
    .got : { *(.got .got.*) } :data
    .dynamic : { *(.dynamic) } :data :dynamic
    .bss : { *(.bss .bss.*) *(COMMON) } :data

    /* Of what the compiler writes for debuggers, ours reads .debug_line only. */
    /DISCARD/ : { *(.debug_info .debug_abbrev .debug_str* .debug_ranges .debug_aranges .debug_loc
                    .debug_frame .debug_pub*) *(.eh_frame*) *(.note .note.*) *(.comment) *(.interp) }
}
