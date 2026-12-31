/* Build a 64-bit x86 ELF file that starts running at kmain. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(kmain)

/* One program header per kind of memory, so Limine can map each with the
   right permissions. FLAGS: 4 = read, 2 = write, 1 = execute. */
PHDRS
{
    limine_requests PT_LOAD FLAGS(6);  /* read + write */
    text            PT_LOAD FLAGS(5);  /* read + execute */
    rodata          PT_LOAD FLAGS(4);  /* read only */
    data            PT_LOAD FLAGS(6);  /* read + write */
    dynamic         PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
    /* The kernel lives in the top 2 GiB of the address space. */
    . = 0xffffffff80000000;
    kernel_start = .;

    .limine_requests : {
        KEEP(*(.limine_requests_start))
        KEEP(*(.limine_requests))
        KEEP(*(.limine_requests_end))
    } :limine_requests

    . = ALIGN(4096);
    text_start = .;
    .text : {
        *(.text .text.*)
    } :text

    . = ALIGN(4096);
    text_end = .;
    rodata_start = .;
    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(4);
        kexports_start = .;             /* what modules may call: kernel/module/kexports.c */
        KEEP(*(.kexports))
        kexports_end = .;
    } :rodata

    .dynsym   : { *(.dynsym) } :rodata
    .dynstr   : { *(.dynstr) } :rodata
    .hash     : { *(.hash) } :rodata
    .gnu.hash : { *(.gnu.hash) } :rodata
    .rela.dyn : { *(.rela.dyn) } :rodata

    . = ALIGN(4096);
    rodata_end = .;
    data_start = .;
    .dynamic : { *(.dynamic) } :data :dynamic
    .got : { *(.got) *(.got.plt) } :data
    .data : {
        *(.data .data.*)
    } :data

    .bss : {
        *(.bss .bss.*)
        *(COMMON)
    } :data

    . = ALIGN(4096);
    kernel_end = .;

    /DISCARD/ : {
        *(.eh_frame*)
        *(.note .note.*)
    }
}
