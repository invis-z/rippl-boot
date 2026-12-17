/* SPDX-License-Identifier: GPL-2.0-or-later */

ENTRY(maskrom_stub_entry)

MEMORY
{
    CODE (rx) : ORIGIN = 0x03050000, LENGTH = 4K
    DATA (rw) : ORIGIN = 0x03004000, LENGTH = 4K
}

SECTIONS
{
    .text : {
        KEEP(*(.maskrom_stub_pad))
        KEEP(*(.text.maskrom_stub_entry))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > CODE

    .data : {
        *(.data*)
        . = ALIGN(4);
    } > DATA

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
