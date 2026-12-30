/* For shared libraries and the programs that use them: the linker's own layout, but
   of what the compiler writes for debuggers, only what ours reads (.debug_line). */
SECTIONS
{
    /DISCARD/ : { *(.debug_info .debug_abbrev .debug_str* .debug_ranges .debug_aranges .debug_loc
                    .debug_frame .debug_pub*) *(.eh_frame*) *(.note .note.*) *(.comment) }
}
INSERT AFTER .debug_line;
