#include "ide_internal.h"

void ide_pio_read_sector(ide_disk_t *disk, u16 *buf) {
    u16 port = disk->ctrl->iobase + IDE_DATA;
    asm volatile("cld; rep insw" : "+D"(buf) : "d"(port), "c"(SECTOR_SIZE / 2) : "memory");
}

void ide_pio_write_sector(ide_disk_t *disk, u16 *buf) {
    u16 port = disk->ctrl->iobase + IDE_DATA;
    asm volatile("cld; rep outsw" : : "S"(buf), "d"(port), "c"(SECTOR_SIZE / 2) : "memory");
}

int ide_pio_ioctl(void *dev, int cmd, void *args, int flags) {
    ide_disk_t *disk = dev;
    switch (cmd) {
        case DEV_CMD_SECTOR_START:
            return 0;
        case DEV_CMD_SECTOR_SIZE:
            return disk->total_lba;
        default:
            panic("device command %d can't recognized\n");
            break;
    }
}

static int pio_read_chunk(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    ide_disk_t *disk = dev;

    if (count == 0 || count > 0xFF)
        return -EINVAL;
    assert(count > 0);
    assert(!get_interrupt_state());     // interrupts must be disabled

    ide_ctrl_t *ctrl = disk->ctrl;

    mutex_lock(&ctrl->lock);

    int ret = -EIO;

    // lock -  select disk - wait - select sector
    // send read cmd - unlock
    ide_select_device(disk, ((lba >> 24) & 0xf) | disk->selector);

    if((ret = ide_busy_wait(ctrl, IDE_SR_DRDY, IDE_TIMEOUT)) < EOK)
        goto rollback;

    ide_select_sector(disk, lba, count);

    task_t *task = running_task();
    ide_completion_t *comp = &completions[ctrl - controllers];

    // arm the completion before the command: the IRQ may land before we sleep
    comp->waiter = task;
    comp->done = false;
    comp->status = 0;

    outb(ctrl->iobase + IDE_COMMAND, IDE_CMD_READ);

    for (size_t i = 0; i < count; i++) {
        if (!comp->done) {
            if ((ret = task_block(task, NULL, TASK_BLOCKED, IDE_TIMEOUT)) < EOK)
                goto rollback;
        }
        if (comp->done && (comp->status & (IDE_SR_ERR | IDE_SR_DWF))) {
            ret = -EIO;
            goto rollback;
        }
        comp->done = false;

        // DRQ, cpu ready to receive data
        if ((ret = ide_busy_wait(ctrl, IDE_SR_DRQ, IDE_TIMEOUT)) < EOK)
            goto rollback;
        // sector i
        u32 offset = ((u32)buf + i * SECTOR_SIZE);
        ide_pio_read_sector(disk, (u16 *)offset);
    }
    ret = EOK;

rollback:
    comp->waiter = NULL;
    mutex_unlock(&ctrl->lock);

    return ret;
}

// A single ATA command moves at most 256 sectors because the count register is
// 8 bit wide: split larger requests here so callers do not have to care.
int ide_pio_read(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    while (count) {
        u8 chunk = count > 0xFF ? 0xFF : (u8)count;
        int ret = pio_read_chunk(dev, buf, chunk, lba, flags);
        if (ret < EOK)
            return ret;
        buf = (char *)buf + ((size_t)chunk * SECTOR_SIZE);
        lba += chunk;
        count -= chunk;
    }
    return EOK;
}

static int pio_write_chunk(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    ide_disk_t *disk = dev;

    if (count == 0 || count > 0xFF)
        return -EINVAL;
    assert(count > 0);
    assert(!get_interrupt_state());

    ide_ctrl_t *ctrl = disk->ctrl;

    mutex_lock(&ctrl->lock);

    int ret = EOK;

    MM_TRACEK("write lab 0x%x\n", lba);

    ide_select_device(disk, ((lba >> 24) & 0xf) | disk->selector);
    if((ret = ide_busy_wait(ctrl, IDE_SR_DRDY, IDE_TIMEOUT)) < EOK)
        goto rollback;
    ide_select_sector(disk, lba, count);

    task_t *task = running_task();
    ide_completion_t *comp = &completions[ctrl - controllers];

    // arm the completion before the command: the IRQ may land before we sleep
    comp->waiter = task;
    comp->done = false;
    comp->status = 0;

    outb(ctrl->iobase + IDE_COMMAND, IDE_CMD_WRITE);

    for (size_t i = 0; i < count; i++) {
        // DRQ: the drive is ready for this sector
        if ((ret = ide_busy_wait(ctrl, IDE_SR_DRQ, IDE_TIMEOUT)) < EOK)
            goto rollback;

        comp->done = false;
        u32 offset = ((u32)buf + i * SECTOR_SIZE);
        ide_pio_write_sector(disk, (u16 *)offset);

        // block until the drive reports the block has been written
        if (!comp->done) {
            if ((ret = task_block(task, NULL, TASK_BLOCKED, IDE_TIMEOUT)) < EOK)
                goto rollback;
        }
        if (comp->status & (IDE_SR_ERR | IDE_SR_DWF)) {
            ret = -EIO;
            goto rollback;
        }
    }
    ret = EOK;

rollback:
    comp->waiter = NULL;
    mutex_unlock(&ctrl->lock);

    return ret;
}

int ide_pio_write(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    while (count) {
        u8 chunk = count > 0xFF ? 0xFF : (u8)count;
        int ret = pio_write_chunk(dev, buf, chunk, lba, flags);
        if (ret < EOK)
            return ret;
        buf = (char *)buf + ((size_t)chunk * SECTOR_SIZE);
        lba += chunk;
        count -= chunk;
    }
    return EOK;
}

int ide_pio_part_ioctl(void *dev, int cmd, void *args, int flags) {
    ide_part_t *part = dev;
    switch (cmd) {
        case DEV_CMD_SECTOR_START:
            return part->start;
        case DEV_CMD_SECTOR_SIZE:
            return part->count;
        default:
            panic("device command %d can't recognized\n");
            break;
    }
}

int ide_pio_part_read(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    ide_part_t *part = dev;
    return ide_pio_read(part->disk, buf, count, lba, flags);
}

int ide_pio_part_wrtie(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    ide_part_t *part = dev;
    return ide_pio_write(part->disk, buf, count, lba, flags);
}
