#ifndef XJOS_BOOT_INFO_H
#define XJOS_BOOT_INFO_H

#include <xjos/types.h>

/*
 * Boot contract between src/boot/loader.asm and the kernel.
 *
 * loader.asm fills one boot_info_t at BOOT_INFO_ADDR (0x3000) and hands its
 * address to _start in EBX. defs.inc carries the same numbers; the static
 * asserts below keep the two sides from drifting.
 */
#define BOOT_MAGIC      0x20250901
#define BOOT_VERSION    1

#define BOOT_INFO_ADDR  0x3000
#define ARDS_BUF_ADDR   0x3100
#define ARDS_MAX        24

typedef struct {
    u32 magic;              /* BOOT_MAGIC */
    u32 version;            /* BOOT_VERSION */
    u32 ards_addr;          /* linear address of the E820 entries */
    u32 ards_count;         /* number of 20-byte entries */
    u32 kernel_start;       /* virtual address the kernel was loaded at */
    u32 kernel_size;        /* bytes of kernel loaded */
    u32 kernel_sectors;     /* sectors the size was rounded up to */
    u32 loader_sectors;     /* sectors the loader itself occupies */
} _packed boot_info_t;

_Static_assert(sizeof(boot_info_t) == 32, "boot_info_t must match loader.asm");

#endif /* XJOS_BOOT_INFO_H */
