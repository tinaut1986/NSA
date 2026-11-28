/* The hook lives in the unused tail of HID's text pages (0x1094C0-0x10A000); its global table is in the unused tail of
   HID's read-only data (0x10B300), written by the .ips too (remapips.c). */
OUTPUT_ARCH(arm)
ENTRY(hook_pad_read)

pad_read = 0x00107A24;
cpad_dirs = 0x00104958;
hid_div = 0x00104060;
srv_get_handle = 0x001025DC;
hid_command_done = 0x00103658;

MEMORY
{
    slack (rx) : ORIGIN = 0x001094C0, LENGTH = 0x0010A000 - 0x001094C0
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
