ENTRY(_start)

SECTIONS {
    . = 0x40000000;

    .text.header : {
        KEEP(*(.text.header))
    }

    . = ALIGN(16);
    .text : {
        *(.text.entry)
        *(.text)
    }

    . = ALIGN(2048);
    .text.vectors : {
        KEEP(*(.text.vectors))
    }

    . = ALIGN(16);
    .rodata : {
        *(.rodata .rodata.*)
    }

    . = ALIGN(16);
    .data : {
        *(.data .data.*)
    }

    /* Keep runtime buffers and stack materialized inside serialized Image */
    . = ALIGN(16);
    .probe_mem : {
        *(.probe_mem .probe_mem.*)
        *(.bss .bss.* COMMON)
    }

    . = ALIGN(16);
    __image_end = .;

    /DISCARD/ : {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
        *(.ARM.*)
    }
}
