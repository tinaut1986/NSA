/* The IR module's hook lives in the unused tail of its text pages (0x110900-0x111000); its global table is in the
   unused tail of its read-only data (0x112600), written by the .ips too (remapips.c). */
OUTPUT_ARCH(arm)
ENTRY(ir_keys_entry)

srv_get_handle = 0x00102250;
cstick_dirs = 0x0010F208;
irrst_initialize = 0x001041A8;
irrst_shutdown = 0x00103F5C;
irrst_free = 0x00100D38;
ir_div = 0x00107CF4;

MEMORY
{
    slack (rx) : ORIGIN = 0x00110900, LENGTH = 0x00111000 - 0x00110900
}

SECTIONS
{
    .text : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    } > slack

    /DISCARD/ : { *(.data .data.* .bss .bss.* .ARM.exidx* .ARM.attributes .comment) }
}
