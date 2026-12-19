#include "ide_internal.h"

void ide_pio_read_sector(ide_disk_t *disk, u16 *buf) {
    u16 port = disk->ctrl->iobase + IDE_DATA;
    insw(port, buf, SECTOR_SIZE / 2);
}

void ide_pio_write_sector(ide_disk_t *disk, u16 *buf) {
    u16 port = disk->ctrl->iobase + IDE_DATA;
    outsw(port, buf, SECTOR_SIZE / 2);
}

int ide_pio_ioctl(void *dev, int cmd, void *args, int flags) {
    (void)args;
    (void)flags;
    ide_disk_t *disk = dev;
    switch (cmd) {
        case DEV_CMD_SECTOR_START:
            return 0;
        case DEV_CMD_SECTOR_SIZE:
            return disk->total_lba;
        default:
            panic("device command %d can't recognized\n", cmd);
            break;
    }
}

static int pio_read_chunk(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    (void)flags;
    ide_disk_t *disk = dev;

    if (count == 0 || count > 0xFF)
        return -EINVAL;

    ide_ctrl_t *ctrl = disk->ctrl;
    ide_completion_t *icomp = &completions[ctrl - controllers];

    mutex_lock(&ctrl->lock);

    int ret = -EIO;

    ide_select_device(disk, ((lba >> 24) & 0xf) | disk->selector);

    if ((ret = ide_busy_wait(ctrl, IDE_SR_DRDY, IDE_TIMEOUT)) < EOK)
        goto rollback;

    ide_select_sector(disk, lba, (u8)count);

    // Arm the completion and issue the command with IF=0 so no IRQ can race
    // before arming or get lost before completion_wait().
    irqsave_t saved = irqsave();
    icomp->dma = false;
    completion_reinit(&icomp->comp);
    outb(ctrl->iobase + IDE_COMMAND, IDE_CMD_READ);
    irqrestore(saved);

    for (size_t i = 0; i < count; i++) {
        u32 status = 0;
        ret = completion_wait(&icomp->comp, IDE_TIMEOUT, &status);
        if (ret < EOK)
            goto rollback;

        if (status & (IDE_SR_ERR | IDE_SR_DWF)) {
            ide_error(ctrl);
            ret = -EIO;
            goto rollback;
        }

        // DRQ, cpu ready to receive data
        if ((ret = ide_busy_wait(ctrl, IDE_SR_DRQ, IDE_TIMEOUT)) < EOK)
            goto rollback;

        u32 offset = ((u32)buf + i * SECTOR_SIZE);
        if (i + 1 < count) {
            // Reading the final word of sector i triggers the drive to prepare
            // sector i+1 and raise the next IRQ; arm BEFORE draining sector i.
            saved = irqsave();
            completion_reinit(&icomp->comp);
            ide_pio_read_sector(disk, (u16 *)offset);
            irqrestore(saved);
        } else {
            ide_pio_read_sector(disk, (u16 *)offset);
        }
    }
    ret = EOK;

rollback:
    completion_disarm(&icomp->comp);
    icomp->dma = false;
    if (ret < EOK)
        ide_reset_controller(ctrl);
    mutex_unlock(&ctrl->lock);

    return ret;
}

// A single ATA command moves at most 256 sectors because the count register is
// 8 bit wide: split larger requests here so callers do not have to care.
int ide_pio_read(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    if (count == 0)
        return -EINVAL;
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
    (void)flags;
    ide_disk_t *disk = dev;

    if (count == 0 || count > 0xFF)
        return -EINVAL;

    ide_ctrl_t *ctrl = disk->ctrl;
    ide_completion_t *icomp = &completions[ctrl - controllers];

    mutex_lock(&ctrl->lock);

    int ret = EOK;

    MM_TRACEK("write lba 0x%x\n", lba);

    ide_select_device(disk, ((lba >> 24) & 0xf) | disk->selector);
    if ((ret = ide_busy_wait(ctrl, IDE_SR_DRDY, IDE_TIMEOUT)) < EOK)
        goto rollback;
    ide_select_sector(disk, lba, (u8)count);

    // ATA PIO write sets DRQ without firing an IRQ on command issue; keep
    // completion disarmed until each sector is written.
    icomp->dma = false;
    completion_disarm(&icomp->comp);
    outb(ctrl->iobase + IDE_COMMAND, IDE_CMD_WRITE);

    for (size_t i = 0; i < count; i++) {
        // DRQ: the drive is ready for this sector
        if ((ret = ide_busy_wait(ctrl, IDE_SR_DRQ, IDE_TIMEOUT)) < EOK)
            goto rollback;

        u32 offset = ((u32)buf + i * SECTOR_SIZE);
        irqsave_t saved = irqsave();
        completion_reinit(&icomp->comp);
        ide_pio_write_sector(disk, (u16 *)offset);
        irqrestore(saved);

        u32 status = 0;
        ret = completion_wait(&icomp->comp, IDE_TIMEOUT, &status);
        if (ret < EOK)
            goto rollback;

        if (status & (IDE_SR_ERR | IDE_SR_DWF)) {
            ide_error(ctrl);
            ret = -EIO;
            goto rollback;
        }
    }
    ret = EOK;

rollback:
    completion_disarm(&icomp->comp);
    icomp->dma = false;
    if (ret < EOK)
        ide_reset_controller(ctrl);
    mutex_unlock(&ctrl->lock);

    return ret;
}

int ide_pio_write(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    if (count == 0)
        return -EINVAL;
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
    (void)args;
    (void)flags;
    ide_part_t *part = dev;
    switch (cmd) {
        case DEV_CMD_SECTOR_START:
            return part->start;
        case DEV_CMD_SECTOR_SIZE:
            return part->count;
        default:
            panic("device command %d can't recognized\n", cmd);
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
