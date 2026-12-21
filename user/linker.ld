/* Lay out a user program: code at 4 MiB, each part on its own pages so
   the kernel can give each the right permissions. */
ENTRY(_start)

PHDRS
{
    text   PT_LOAD FLAGS(5);    /* read + execute */
    rodata PT_LOAD FLAGS(4);    /* read only      */
    data   PT_LOAD FLAGS(6);    /* read + write   */
}

SECTIONS
{
    . = 0x400000;
    .text : { *(.text .text.*) } :text

    . = ALIGN(4096);
    .rodata : { *(.rodata .rodata.*) } :rodata

    . = ALIGN(4096);
    .data : { *(.data .data.*) } :data
    .bss : { *(.bss .bss.*) *(COMMON) } :data

    /DISCARD/ : { *(.eh_frame*) *(.note .note.*) *(.comment) }
}
