; Shared constants for boot.asm and loader.asm.
; Keep the numbers in sync with src/include/xjos/boot_info.h.
%ifndef XJOS_BOOT_DEFS
%define XJOS_BOOT_DEFS

; boot_info_t contract (see src/include/xjos/boot_info.h)
%define BOOT_MAGIC      0x20250901
%define BOOT_VERSION    1
%define BOOT_INFO_ADDR  0x3000      ; loader fills this, kernel start.asm reads it
%define ARDS_BUF_ADDR   0x3100      ; E820 entries, 20 bytes each
%define ARDS_MAX        24          ; buffer capacity in entries
%define BOOT_STACK_TOP  0x90000     ; boot stack top (PM view); see KERNEL_MAP_BITS 0x6000, must stay clear of 0x2000-0x6100

; disks and load addresses
%define LOADER_LBA      2
%define LOADER_LOAD     0x1000
%define LOADER_MAX_SEC  12          ; boot.asm refuses a header claiming more
%define KERNEL_LBA      10
%define KERNEL_LOAD     0x10000
%define KERNEL_BLOCK    200         ; sectors per ata_read_sectors call

; protected mode selectors (GDT built below)
%define CODE_SEL        0x08
%define DATA_SEL        0x10

; early IDT used before the kernel installs its own
%define IDT_ADDR        0x3800
%define IDT_ENTRIES     32

; primary ATA channel
%define ATA_IO          0x1F0
%define ATA_DATA        (ATA_IO + 0)
%define ATA_ERROR       (ATA_IO + 1)
%define ATA_SECCOUNT    (ATA_IO + 2)
%define ATA_LBA0        (ATA_IO + 3)
%define ATA_LBA1        (ATA_IO + 4)
%define ATA_LBA2        (ATA_IO + 5)
%define ATA_DRIVE       (ATA_IO + 6)
%define ATA_STATUS      (ATA_IO + 7)
%define ATA_CMD         (ATA_IO + 7)

%define ATA_SR_ERR      0x01
%define ATA_SR_DRQ      0x08
%define ATA_SR_DF       0x20
%define ATA_SR_BSY      0x80
%define ATA_CMD_READ    0x20
%define ATA_POLL_MAX    0x00040000  ; poll budget for a stuck controller

%endif
