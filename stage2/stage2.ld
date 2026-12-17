/* SPDX-License-Identifier: GPL-2.0-or-later */

ENTRY(stage2_reset_stub)

MEMORY
{
    /* Stage 2 relocates from 0x03000000 into top 24 KiB of Core 0 SRAM (leaving 8 KiB stack). */
    STAGE2_RAM (rwx) : ORIGIN = 0x03098000, LENGTH = 24K
}

_stage2_load_addr = 0x03000000;
_stage2_run_addr  = ORIGIN(STAGE2_RAM);
_stage2_stack_top = 0x030A0000;
_stage2_entry_rom = (_stage2_load_addr + (stage2_reset_stub - _stage2_run_addr)) | 1;

SECTIONS
{
    .text : {
        KEEP(*(.stage2_vectors))
        . = 0x40; /* RB_IDB_STAGE2_HEADER_OFFSET: BootStage2Header follows the 16 vectors */
        KEEP(*(.stage2_header))
        KEEP(*(.stage2_entry))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > STAGE2_RAM

    .data : {
        *(.data*)
        . = ALIGN(4);
    } > STAGE2_RAM

    _stage2_image_end  = .;
    _stage2_image_size = _stage2_image_end - _stage2_run_addr;

    .bss (NOLOAD) : {
        . = ALIGN(4);
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } > STAGE2_RAM

    ASSERT(_stage2_image_size <= 16380, "Stage 2 exceeds its 32 ID block sectors (16,380 bytes before RK26)")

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
