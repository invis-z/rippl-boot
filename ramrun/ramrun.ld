/* SPDX-License-Identifier: GPL-2.0-or-later */

ENTRY(ramrun_reset)

MEMORY
{
    /* The boot ROM downloads RAM-run code to 0x03000000 (max 65,533 bytes); .bss sits above code. */
    RAMRUN_CODE (rwx) : ORIGIN = 0x03000000, LENGTH = 65533
    RAMRUN_BSS  (rw)  : ORIGIN = 0x03018000, LENGTH = 128K
}

_ramrun_stack_top = 0x03040000;

SECTIONS
{
    .text : {
        KEEP(*(.ramrun_vectors))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > RAMRUN_CODE

    .data : {
        *(.data*)
        . = ALIGN(4);
    } > RAMRUN_CODE

    _ramrun_image_size = . - ORIGIN(RAMRUN_CODE);
    ASSERT(_ramrun_image_size <= 65533, "RAM-run binary exceeds RKNanoD maskrom limit (65,533 bytes)")

    .bss (NOLOAD) : {
        . = ALIGN(4);
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > RAMRUN_BSS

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
