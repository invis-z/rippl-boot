/* SPDX-License-Identifier: GPL-2.0-or-later */

ENTRY(recovery_reset)

MEMORY
{
    /* Loaded by Stage 2 into 0x03050000..0x03090000 (256 KiB), with stack at 0x03004000. */
    REC_RAM (rwx) : ORIGIN = 0x03050000, LENGTH = 256K
}

_rec_stack_top = 0x03004000;

SECTIONS
{
    .text : {
        KEEP(*(.rec_vectors))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > REC_RAM

    .data : {
        *(.data*)
        . = ALIGN(4);
    } > REC_RAM

    .bss (NOLOAD) : {
        . = ALIGN(4);
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > REC_RAM

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment*)
    }

    /* Build metadata and DWARF debug info (newlib-nano ships it) for tools; not loaded. */
    .ARM.attributes 0 : { KEEP(*(.ARM.attributes)) }
    .debug_info 0 : { *(.debug_info) }
    .debug_abbrev 0 : { *(.debug_abbrev) }
    .debug_aranges 0 : { *(.debug_aranges) }
    .debug_frame 0 : { *(.debug_frame) }
    .debug_line 0 : { *(.debug_line) }
    .debug_line_str 0 : { *(.debug_line_str) }
    .debug_loclists 0 : { *(.debug_loclists) }
    .debug_rnglists 0 : { *(.debug_rnglists) }
    .debug_str 0 : { *(.debug_str) }

    /*
     * ARM/Thumb glue, veneers and IFUNC tables are always empty on this Thumb-only core.
     * Listing them lets --orphan-handling=error report only sections the code itself adds.
     */
    .toolchain_stubs (NOLOAD) : {
        *(.glue_7) *(.glue_7t) *(.vfp11_veneer) *(.v4_bx) *(.iplt) *(.rel.iplt) *(.igot.plt)
    }
    ASSERT(SIZEOF(.toolchain_stubs) == 0, "unexpected ARM/Thumb glue or IFUNC code")
}
