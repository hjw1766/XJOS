#include <xjos/memory.h>
#include <xjos/string.h>
#include <drivers/device.h>
#include <xjos/stdio.h>
#include <xjos/errno.h>
#include <xjos/assert.h>
#include <xjos/debug.h>

#define SECTOR_SIZE 512

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#define RAMDISK_NR 4

typedef struct ramdisk_t {
    u8 *start;    // Pointer to the start of the ramdisk memory
    u32 size;     // Size of the ramdisk in bytes
} ramdisk_t;

static ramdisk_t ramdisks[RAMDISK_NR];

int ramdisk_ioctl(void *dev, int cmd, void *args, int flags) {
    ramdisk_t *disk = dev;
    switch (cmd) {
        case DEV_CMD_SECTOR_START:
            return 0;
        case DEV_CMD_SECTOR_SIZE:
            return disk->size / SECTOR_SIZE;
        default:
            panic("device command %d can't recognized!!!\n", cmd);
            break;
    }
}

int ramdisk_read(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    ramdisk_t *disk = dev;
    if (count == 0 || count > 0xFF)
        return -EINVAL;
    void *addr = disk->start + lba * SECTOR_SIZE;
    u32 len = count * SECTOR_SIZE;
    if ((u32)addr + len > (u32)disk->start + disk->size)
        return -EIO;
    memcpy(buf, addr, len);
    return EOK;
}

int ramdisk_write(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    ramdisk_t *disk = dev;
    if (count == 0 || count > 0xFF)
        return -EINVAL;
    void *addr = disk->start + lba * SECTOR_SIZE;
    u32 len = count * SECTOR_SIZE;
    if ((u32)addr + len > (u32)disk->start + disk->size)
        return -EIO;
    memcpy(addr, buf, len);
    return EOK;
}

void ramdisk_init() {
    LOGK("ramdisk init...\n");

    u32 size = KERNEL_RAMDISK_SIZE / RAMDISK_NR;
    assert(size % SECTOR_SIZE == 0);

    char name[32];
    
    for (size_t i = 0; i < RAMDISK_NR; i++) {
        ramdisk_t *ramdisk = &ramdisks[i];
        ramdisk->start = (u8 *)(KERNEL_RAMDISK_MEM + size * i);
        ramdisk->size = size;
        sprintf(name, "md%c", i + 'a');
        device_install(DEV_BLOCK, DEV_RAMDISK, ramdisk, name, 0,
            &(device_ops_t){ramdisk_ioctl, ramdisk_read, ramdisk_write});
    }
}