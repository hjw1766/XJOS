/*
 * XJOS kernel linker script.
 *
 * Why this exists: the kernel used to be linked with "-Ttext 0x10000" only, which
 * leaves section placement to the toolchain defaults.  binutils >= 2.31 defaults to
 * "-z separate-code", so .rodata/.eh_frame could be placed in a separate PT_LOAD at
 * the default 0x08048000 base.  objcopy -O binary then padded the 0x10000..0x08048000
 * hole into build/system.bin (134 MB), which broke the image size guard and made the
 * loader read a bogus KERNEL_SIZE.
 *
 * This script pins the whole kernel to one contiguous image starting at ENTRYPOINT
 * (makefile: ENTRYPOINT := 0x10000), which is exactly where loader.asm jumps.
 * Keep all allocatable sections inside one PT_LOAD; the boot loader loads that flat
 * image verbatim.
 */

OUTPUT_FORMAT("elf32-i386")
OUTPUT_ARCH(i386)
ENTRY(_start)

ENTRYPOINT_ADDR = 0x10000;

SECTIONS
{
    . = ENTRYPOINT_ADDR;
    __kernel_start = .;

    /* start.o is first in the link list, so _start lands at ENTRYPOINT_ADDR. */
    .text : ALIGN(16)
    {
        __text_start = .;
        *(.text)
        *(.text.*)
        __text_end = .;
    }

    .rodata : ALIGN(16)
    {
        __rodata_start = .;
        *(.rodata)
        *(.rodata.*)
        __rodata_end = .;
    }

    .data : ALIGN(16)
    {
        __data_start = .;
        *(.data)
        *(.data.*)
        __data_end = .;
    }

    .bss (NOLOAD) : ALIGN(16)
    {
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        __bss_end = .;
    }

    /* Not part of the flat image. */
    /DISCARD/ :
    {
        *(.eh_frame)
        *(.eh_frame_hdr)
        *(.comment)
        *(.note)
        *(.note.*)
    }

    __kernel_end = .;

    /* The loader jumps to a fixed address; fail the link if it drifts. */
    ASSERT(_start == ENTRYPOINT_ADDR,
           "kernel entry must be at ENTRYPOINT_ADDR (0x10000): check that start.o is linked first")
    ASSERT(__kernel_end - __kernel_start <= 512000,
           "kernel image exceeds the 1000-sector budget reserved in image.mk")
}
