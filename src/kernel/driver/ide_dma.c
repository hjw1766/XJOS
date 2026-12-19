#include "ide_internal.h"

bool ide_dma_drive_capable(ide_disk_t *disk) {
    ide_ctrl_t *ctrl = disk->ctrl;
    if (ctrl->iotype != IDE_TYPE_DMA)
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

    // 设置读写并确保停止位
    outb(ctrl->bmbase + BM_COMMAND_REG, (u8)(cmd | BM_CR_STOP));

    // 清除中断和错误位 (write-1-to-clear)
    outb(ctrl->bmbase + BM_STATUS_REG, (u8)(inb(ctrl->bmbase + BM_STATUS_REG) | BM_SR_INT | BM_SR_ERR));

    return EOK;
}

void ide_start_dma(ide_ctrl_t *ctrl) {
    outb(ctrl->bmbase + BM_COMMAND_REG, (u8)(inb(ctrl->bmbase + BM_COMMAND_REG) | BM_CR_START));
}

err_t ide_stop_dma(ide_ctrl_t *ctrl) {
    // 停止 DMA 传输
    outb(ctrl->bmbase + BM_COMMAND_REG, (u8)(inb(ctrl->bmbase + BM_COMMAND_REG) & (~BM_CR_START)));

    // 获取 DMA 状态
    u8 status = inb(ctrl->bmbase + BM_STATUS_REG);

    // 清除中断和错误位
    outb(ctrl->bmbase + BM_STATUS_REG, (u8)(status | BM_SR_INT | BM_SR_ERR));

    // 检测错误
    if (status & BM_SR_ERR) {
        LOGK("IDE dma error %02X\n", status);
        return -EIO;
    }
    return EOK;
}

err_t ide_dma_transfer(ide_disk_t *disk, void *buf, u8 count, idx_t lba, u8 bm_cmd, u8 ata_cmd) {
    if (count == 0)
        return -EINVAL;

    err_t ret = EOK;
    err_t stop_ret = EOK;
    ide_ctrl_t *ctrl = disk->ctrl;
    ide_completion_t *icomp = &completions[ctrl - controllers];
    bool dma_started = false;

    mutex_lock(&ctrl->lock);

    if (!disk->dma) {
        ret = -ENODEV;
        goto rollback;
    }

    ide_select_device(disk, ((lba >> 24) & 0xf) | disk->selector);
    if ((ret = ide_busy_wait(ctrl, IDE_SR_DRDY, IDE_TIMEOUT)) < EOK)
        goto rollback;

    if ((ret = ide_setup_dma(ctrl, bm_cmd, buf, (u32)count * SECTOR_SIZE)) < EOK)
        goto rollback;

    ide_select_sector(disk, lba, count);

    // Arm completion, send command and start Bus Master DMA with IF=0 so the
    // completion cannot be missed if the IRQ lands before we sleep.
    irqsave_t saved = irqsave();
    icomp->dma = true;
    completion_reinit(&icomp->comp);
    outb(ctrl->iobase + IDE_COMMAND, ata_cmd);
    ide_start_dma(ctrl);
    dma_started = true;
    irqrestore(saved);

    u32 payload = 0;
    ret = completion_wait(&icomp->comp, IDE_TIMEOUT, &payload);
    if (ret < EOK) {
        LOGK("ide dma error occur!!! %d\n", ret);
        goto rollback;
    }

    u8 ata_status = (u8)(payload & 0xFF);
    u8 bm_irq_status = (u8)((payload >> 8) & 0xFF);

    stop_ret = ide_stop_dma(ctrl);
    dma_started = false;

    if (ata_status & (IDE_SR_ERR | IDE_SR_DWF)) {
        ide_error(ctrl);
        ret = -EIO;
        goto rollback;
    }
    if ((bm_irq_status & BM_SR_ERR) || stop_ret < EOK) {
        ret = -EIO;
        goto rollback;
    }
    // Require positive hardware completion evidence: BM_SR_INT must be latched,
    // BM_SR_ACT must be cleared (full PRD transferred), and ATA must be !BSY.
    if (!(bm_irq_status & BM_SR_INT) || (bm_irq_status & BM_SR_ACT) || (ata_status & IDE_SR_BSY)) {
        LOGK("ide dma incomplete status ata=0x%02x bm=0x%02x\n", ata_status, bm_irq_status);
        ret = -EIO;
        goto rollback;
    }

rollback:
    // Stop Bus Master DMA first so hardware stops accessing buf before reset/unlock.
    if (dma_started) {
        stop_ret = ide_stop_dma(ctrl);
        dma_started = false;
        if (ret == EOK && stop_ret < EOK)
            ret = stop_ret;
    }
    completion_disarm(&icomp->comp);
    icomp->dma = false;
    if (ret < EOK)
        ide_reset_controller(ctrl);
    mutex_unlock(&ctrl->lock);
    return ret;
}

int ide_udma_read(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    (void)flags;
    if (count == 0 || count > 0xFF)
        return -EINVAL;
    MM_TRACEK("IDE dma read lba 0x%x\n", lba);
    return ide_dma_transfer((ide_disk_t *)dev, buf, (u8)count, lba, BM_CR_READ, IDE_CMD_READ_UDMA);
}

int ide_udma_write(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    (void)flags;
    if (count == 0 || count > 0xFF)
        return -EINVAL;
    MM_TRACEK("IDE dma write lba 0x%x\n", lba);
    return ide_dma_transfer((ide_disk_t *)dev, buf, (u8)count, lba, BM_CR_WRITE, IDE_CMD_WRITE_UDMA);
}
