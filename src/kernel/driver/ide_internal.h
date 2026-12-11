#include <hardware/ide.h>
#include <hardware/io.h>
#include <xjos/printk.h>
#include <xjos/stdio.h>
#include <xjos/memory.h>
#include <xjos/interrupt.h>
#include <xjos/task.h>
#include <xjos/string.h>
#include <xjos/debug.h>
#include <xjos/assert.h>
#include <drivers/device.h>
#include <xjos/timer.h>
#include <xjos/errno.h>
#include <hardware/pci.h>


#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#define IDE_TIMEOUT 60000

// IDE Reg Addresses
#define IDE_IOBASE_PRIMARY 0x1F0    // master
#define IDE_IOBASE_SECONDARY 0x170  // slave

// IDE Register Offsets (relative to iobase, e.g., 0x1F0)
#define IDE_DATA 0x0000     // Data Register (Read/Write data)
#define IDE_ERR 0x0001      // Error Register (Read)
#define IDE_FEATURE 0x0001  // Feature Register (Write)
#define IDE_SECTOR 0x0002   // Sector Count Register
#define IDE_LBA_LOW 0x0003  // LBA Low Byte Register
#define IDE_CHS_SECTOR 0x0003 // CHS Sector location
#define IDE_LBA_MID 0x0004  // LBA Mid Byte Register
#define IDE_CHS_CYL 0x0004    // CHS Cylinder low byte
#define IDE_LBA_HIGH 0x0005 // LBA High Byte Register
#define IDE_CHS_CYH 0x0005    // CHS Cylinder high byte
#define IDE_HDDEVSEL 0x0006 // Drive/Head Select Register
#define IDE_STATUS 0x0007   // Status Register (Read)
#define IDE_COMMAND 0x0007  // Command Register (Write)

// These are on the second IO range (iobase + 0x206)
#define IDE_ALT_STATUS 0x0206 // Alternate Status Register (Read)
#define IDE_CONTROL 0x0206    // Device Control Register (Write)
#define IDE_DEVCTRL 0x0206    // (Alias for Device Control)

// IDE Commands (written to IDE_COMMAND register)
#define IDE_CMD_READ 0x20     // Read Sectors
#define IDE_CMD_WRITE 0x30    // Write Sectors
#define IDE_CMD_IDENTIFY 0xEC // Identify Drive
#define IDE_CMD_DIAGNOSTIC 0x90 // Run Diagnostics
#define IDE_CMD_READ_UDMA 0xC8  // UDMA read
#define IDE_CMD_WRITE_UDMA 0xCA // UDMA write

// IDE Status Register Bits (read from IDE_STATUS or IDE_ALT_STATUS)
#define IDE_SR_NULL 0x00 // NULL
#define IDE_SR_ERR 0x01  // Error
#define IDE_SR_IDX 0x02  // Index
#define IDE_SR_CORR 0x04 // Corrected data
#define IDE_SR_DRQ 0x08  // Data Request (Ready to transfer data)
#define IDE_SR_DSC 0x10  // Drive seek complete
#define IDE_SR_DWF 0x20  // Drive write fault
#define IDE_SR_DRDY 0x40 // Drive ready (Ready for command)
#define IDE_SR_BSY 0x80  // Controller busy

// IDE Control Register Bits (written to IDE_CONTROL)
#define IDE_CTRL_HD15 0x00 // Use 4 bits for head (not used, was 0x08)
#define IDE_CTRL_SRST 0x04 // Soft reset
#define IDE_CTRL_NIEN 0x02 // Disable interrupts

// IDE Error Register Bits (read from IDE_ERR)
#define IDE_ER_AMNF 0x01  // Address mark not found
#define IDE_ER_TK0NF 0x02 // Track 0 not found
#define IDE_ER_ABRT 0x04  // Abort
#define IDE_ER_MCR 0x08   // Media change requested
#define IDE_ER_IDNF 0x10  // Sector id not found
#define IDE_ER_MC 0x20    // Media change
#define IDE_ER_UNC 0x40   // Uncorrectable data error
#define IDE_ER_BBK 0x80   // Bad block

// Values for IDE_HDDEVSEL register (Drive Select)
#define IDE_LBA_MASTER 0b11100000 // LBA Mode, Master Drive (0xE0)
#define IDE_LBA_SLAVE 0b11110000  // LBA Mode, Slave Drive (0xF0)
#define IDE_SEL_MASK 0b10110000   // CHS Mode MASK

#define IDE_INTERFACE_UNKNOWN 0
#define IDE_INTERFACE_ATA 1
#define IDE_INTERFACE_ATAPI 2

#define BM_COMMAND_REG 0 // 命令寄存器偏移
#define BM_STATUS_REG 2  // 状态寄存器偏移
#define BM_PRD_ADDR 4    // PRD 地址寄存器偏移

// 总线主控命令寄存器
#define BM_CR_STOP 0x00  // 终止传输
#define BM_CR_START 0x01 // 开始传输
#define BM_CR_WRITE 0x00 // 主控写磁盘
#define BM_CR_READ 0x08  // 主控读磁盘

// 总线主控状态寄存器
#define BM_SR_ACT 0x01     // 激活
#define BM_SR_ERR 0x02     // 错误
#define BM_SR_INT 0x04     // 中断信号生成
#define BM_SR_DRV0 0x20    // 驱动器 0 可以使用 DMA 方式
#define BM_SR_DRV1 0x40    // 驱动器 1 可以使用 DMA 方式
#define BM_SR_SIMPLEX 0x80 // 仅单纯形操作

#define IDE_LAST_PRD 0x80000000 // 最后一个描述符

#define PCI_IDE_BUS_MASTER_BAR PCI_CONF_BASE_ADDR4

#define PCI_IDE_PROGIF_PRIMARY_NATIVE 0x01
#define PCI_IDE_PROGIF_SECONDARY_NATIVE 0x04
#define PCI_IDE_PROGIF_BUS_MASTER 0x80

typedef enum PART_FS {
    PART_FS_FAT12 = 1,      // fat 12
    PART_FS_EXTENDED = 5,   // extend part
    PART_FS_MINIX = 0x80,   // minux
    PART_FS_LINUX = 0x83    // linux
}PART_FS;

/*
 * This structure maps the 512-byte data block returned by
 * the ATA IDENTIFY DEVICE command. The comments indicate the
 * word offset (1 word = 2 bytes) as per the specification.
 */
typedef struct ide_params_t
{
    u16 config;                     // 0: General configuration bits
    u16 cylinders;                  // 01: Number of cylinders
    u16 RESERVED;                   // 02: Reserved
    u16 heads;                      // 03: Number of heads
    u16 RESERVED[5 - 3];            // 04-05: Reserved (vendor specific)
    u16 sectors;                    // 06: Sectors per track
    u16 RESERVED[9 - 6];            // 07-09: Reserved (vendor specific)
    u8 serial[20];                  // 10-19: Serial number (ASCII)
    u16 RESERVED[22 - 19];          // 20-22: Reserved
    u8 firmware[8];                 // 23-26: Firmware version (ASCII)
    u8 model[40];                   // 27-46: Model number (ASCII)
    u8 drq_sectors;                 // 47: Max sectors per DRQ (older drives)
    u8 RESERVED[3];                 // 48: Reserved
    u16 capabilities;               // 49: Capabilities (e.g., LBA support)
    u16 RESERVED[59 - 49];          // 50-59: Reserved
    u32 total_lba;                  // 60-61: Total number of LBA sectors (if LBA supported)
    u16 RESERVED;                   // 62: Reserved
    u16 mdma_mode;                  // 63: Multiword DMA mode
    u8 RESERVED;                    // 64: Reserved
    u8 pio_mode;                    // 64: PIO mode
    u16 RESERVED[79 - 64];          // 65-79: Reserved (See ATA specification)
    u16 major_version;              // 80: Major version number
    u16 minor_version;              // 81: Minor version number
    u16 commmand_sets[87 - 81];     // 82-87: Supported command sets
    u16 RESERVED[118 - 87];         // 88-118: Reserved
    u16 support_settings;           // 119: Supported settings
    u16 enable_settings;            // 120: Enabled settings
    u16 RESERVED[221 - 120];        // 121-221: Reserved
    u16 transport_major;            // 222: Transport major version
    u16 transport_minor;            // 223: Transport minor version
    u16 RESERVED[254 - 223];        // 224-254: Reserved
    u16 integrity;                  // 255: Checksum / Integrity word
} _packed ide_params_t;


extern ide_ctrl_t controllers[IDE_CTRL_NR];

// A command completes exactly once: an IRQ marks it done and records the
// status register, or the caller times out. Checking `done` before sleeping
// closes the window where the interrupt lands before the task blocks.
typedef struct ide_completion_t {
    task_t *waiter;
    bool done;
    u8 status;
} ide_completion_t;

extern ide_completion_t completions[IDE_CTRL_NR];

bool ide_legacy_compat_mode(pci_device_t *device);
bool ide_bus_master_capable(pci_device_t *device);
bool ide_find_bus_master_base(pci_device_t *device, u16 *bmbase);
void ide_handler(int vector);
void ide_delay();
void ide_error(ide_ctrl_t *ctrl);
err_t ide_busy_wait(ide_ctrl_t *ctrl, u8 mask, int timeout_ms);
err_t ide_reset_controller(ide_ctrl_t *ctrl);
void ide_select_device(ide_disk_t *disk, u8 devsel);
void ide_select_drive(ide_disk_t *disk);
void ide_select_sector(ide_disk_t *disk, u32 lba, u8 count);
void ide_pio_read_sector(ide_disk_t *disk, u16 *buf);
void ide_pio_write_sector(ide_disk_t *disk, u16 *buf);
int ide_pio_ioctl(void *dev, int cmd, void *args, int flags);
int ide_pio_read(void *dev, void *buf, size_t count, idx_t lba, int flags);
int ide_pio_write(void *dev, void *buf, size_t count, idx_t lba, int flags);
int ide_pio_part_ioctl(void *dev, int cmd, void *args, int flags);
int ide_pio_part_read(void *dev, void *buf, size_t count, idx_t lba, int flags);
int ide_pio_part_wrtie(void *dev, void *buf, size_t count, idx_t lba, int flags);
bool ide_dma_drive_capable(ide_disk_t *disk);
err_t ide_setup_dma(ide_ctrl_t *ctrl, int cmd, char *buf, u32 len);
void ide_start_dma(ide_ctrl_t *ctrl);
err_t ide_stop_dma(ide_ctrl_t *ctrl);
err_t ide_dma_transfer(ide_disk_t *disk, void *buf, u8 count, idx_t lba, u8 bm_cmd, u8 ata_cmd);
err_t ide_udma_read(ide_disk_t *disk, void *buf, u8 count, idx_t lba);
err_t ide_udma_write(ide_disk_t *disk, void *buf, u8 count, idx_t lba);
err_t ide_probe_device(ide_disk_t *disk);
int ide_interface_type(ide_disk_t *disk);
void ide_fixstrings(char *buf, u32 len);
err_t ide_identify(ide_disk_t *disk, u16 *buf);
void ide_part_init(ide_disk_t *disk, u16 *buf);
void ide_ctrl_init();
void ide_install();
void ide_init();
