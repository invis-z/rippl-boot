/* SPDX-License-Identifier: GPL-2.0-or-later */

ENTRY(stage1_reset)

MEMORY
{
    STAGE1_RAM (rwx) : ORIGIN = 0x03000000, LENGTH = 508
}

SECTIONS
{
    .text : {
        KEEP(*(.vectors))
        *(.text*)
        *(.rodata*)
    } > STAGE1_RAM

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

    ASSERT(SIZEOF(.text) <= 508, "Stage 1 exceeds its one ID block sector (508 bytes before RK26)")
}
