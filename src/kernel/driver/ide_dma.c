#include "ide_internal.h"

bool ide_dma_drive_capable(ide_disk_t *disk) {
    ide_ctrl_t *ctrl = disk->ctrl;
    if (ctrl->iotype != IDE_TYPE_DMA || !ctrl->bmbase)
        return false;

    u8 status = inb(ctrl->bmbase + BM_STATUS_REG);
    return disk->master ? (status & BM_SR_DRV0) : (status & BM_SR_DRV1);
}

err_t ide_setup_dma(ide_ctrl_t *ctrl, int cmd, char *buf, u32 len) {
    // 跨页面 DMA 是不允许的，必须保证 buf + len 不跨页
    if ((((u32)buf + len) > (((u32)buf & (~0xFFF)) + PAGE_SIZE)) || len == 0 || len > 0x10000) {
        LOGK("IDE dma invalid buffer %p len %u\n", buf, len);
        return -EINVAL;
    }

    // set prdt
    ctrl->prd.addr = get_paddr((u32)buf);
    if (!ctrl->prd.addr)
        return -EFAULT;
    ctrl->prd.len = (len & 0xFFFF) | IDE_LAST_PRD; // 设置最后一个描述符标志

    // 设置 prd 地址
    u32 prd_paddr = get_paddr((u32)&ctrl->prd);
    if (!prd_paddr)
        return -EFAULT;
    outl(ctrl->bmbase + BM_PRD_ADDR, prd_paddr);

    // 设置读写
    outb(ctrl->bmbase + BM_COMMAND_REG, cmd | BM_CR_STOP);

    // 设置中断和错误
    outb(ctrl->bmbase + BM_STATUS_REG, inb(ctrl->bmbase + BM_STATUS_REG) | BM_SR_INT | BM_SR_ERR);

    return EOK;
}

void ide_start_dma(ide_ctrl_t *ctrl) {
    outb(ctrl->bmbase + BM_COMMAND_REG, inb(ctrl->bmbase + BM_COMMAND_REG) | BM_CR_START);
}

err_t ide_stop_dma(ide_ctrl_t *ctrl) {
    // 停止 DMA 传输
    outb(ctrl->bmbase + BM_COMMAND_REG, inb(ctrl->bmbase + BM_COMMAND_REG) & (~BM_CR_START));

    // 获取 DMA 状态
    u8 status = inb(ctrl->bmbase + BM_STATUS_REG);

    // 清除中断和错误位
    outb(ctrl->bmbase + BM_STATUS_REG, status | BM_SR_INT | BM_SR_ERR);

    // 检测错误
    if (status & BM_SR_ERR) {
        LOGK("IDE dma error %02X\n", status);
        return -EIO;
    }
    return EOK;
}

err_t ide_dma_transfer(ide_disk_t *disk, void *buf, u8 count, idx_t lba, u8 bm_cmd, u8 ata_cmd) {
    assert(count > 0);
    assert(!get_interrupt_state());

    err_t ret = EOK;
    err_t stop_ret = EOK;
    ide_ctrl_t *ctrl = disk->ctrl;
    task_t *task = running_task();
    ide_completion_t *comp = &completions[ctrl - controllers];
    bool dma_started = false;

    mutex_lock(&ctrl->lock);

    if (!disk->dma) {
        ret = -ENODEV;
        goto rollback;
    }

    if (comp->waiter) {
        ret = -EBUSY;
        goto rollback;
    }

    ide_select_device(disk, ((lba >> 24) & 0xf) | disk->selector);
    if ((ret = ide_busy_wait(ctrl, IDE_SR_DRDY, IDE_TIMEOUT)) < EOK)
        goto rollback;

    // 设置 DMA
    if ((ret = ide_setup_dma(ctrl, bm_cmd, buf, count * SECTOR_SIZE)) < EOK)
        goto rollback;

    // arm the completion before the command: the IRQ may land before we sleep
    comp->waiter = task;
    comp->done = false;
    comp->status = 0;

    // 选择扇区
    ide_select_sector(disk, lba, count);

    outb(ctrl->iobase + IDE_COMMAND, ata_cmd);

    ide_start_dma(ctrl);
    dma_started = true;

    if ((ret = task_block(task, NULL, TASK_BLOCKED, IDE_TIMEOUT)) < EOK) {
        LOGK("ide dma error occur!!! %d\n", ret);
        goto rollback;
    }

    if (!comp->done) {
        ret = -EIO; // completion never fired
        goto rollback;
    }
    if (comp->status & (IDE_SR_ERR | IDE_SR_DWF)) {
        ret = -EIO;
        goto rollback;
    }

    stop_ret = ide_stop_dma(ctrl);
    dma_started = false;
    if (stop_ret < EOK)
        ret = stop_ret;

rollback:
    comp->waiter = NULL;
    if (dma_started) {
        stop_ret = ide_stop_dma(ctrl);
        if (ret == EOK && stop_ret < EOK)
            ret = stop_ret;
    }
    if (ret < EOK)
        ide_reset_controller(ctrl);
    mutex_unlock(&ctrl->lock);
    return ret;
}

err_t ide_udma_read(ide_disk_t *disk, void *buf, u8 count, idx_t lba) {
    MM_TRACEK("IDE dma read lba 0x%x\n", lba);
    return ide_dma_transfer(disk, buf, count, lba, BM_CR_READ, IDE_CMD_READ_UDMA);
}

err_t ide_udma_write(ide_disk_t *disk, void *buf, u8 count, idx_t lba) {
    MM_TRACEK("IDE dma write lba 0x%x\n", lba);
    return ide_dma_transfer(disk, buf, count, lba, BM_CR_WRITE, IDE_CMD_WRITE_UDMA);
}
