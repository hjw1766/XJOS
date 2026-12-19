#include "ide_internal.h"

ide_ctrl_t controllers[IDE_CTRL_NR];
ide_completion_t completions[IDE_CTRL_NR];

bool ide_legacy_compat_mode(pci_device_t *device) {
    u8 prog_if = device->classcode & 0xFF;
    return !(prog_if & (PCI_IDE_PROGIF_PRIMARY_NATIVE | PCI_IDE_PROGIF_SECONDARY_NATIVE));
}

bool ide_bus_master_capable(pci_device_t *device) {
    return !!(device->classcode & PCI_IDE_PROGIF_BUS_MASTER);
}

bool ide_find_bus_master_base(pci_device_t *device, u16 *bmbase) {
    u32 bar = pci_inl(device->bus, device->dev, device->func, PCI_IDE_BUS_MASTER_BAR);

    if (!(bar & 1))
        return false;

    bar &= PCI_BAR_IO_MASK;
    if (!bar)
        return false;

    *bmbase = (u16)bar;
    return true;
}

void ide_handler(int vector) {
    send_eoi(vector);

    // exp. vector = 0x20 + 0xe = 0x2e, 0x2e - 0x20 - 0xe = 0
    int idx = vector - IRQ_HARDDISK - 0x20;
    if (idx < 0 || idx >= IDE_CTRL_NR)
        return;

    ide_ctrl_t *ctrl = &controllers[idx];
    ide_completion_t *icomp = &completions[idx];

    // Always read IDE_STATUS to clear the hardware IRQ line.
    u8 state = inb(ctrl->iobase + IDE_STATUS);
    MM_TRACEK("harddisk interrupt vector %d state 0x%x\n", vector, state);

    if (!completion_armed(&icomp->comp))
        return;

    u32 payload = state;
    if (icomp->dma) {
        u8 bm_status = inb(ctrl->bmbase + BM_STATUS_REG);
        bool bm_err = !!(bm_status & BM_SR_ERR);
        bool ata_err = !(state & IDE_SR_BSY) && !!(state & (IDE_SR_ERR | IDE_SR_DWF));
        bool bm_int = !!(bm_status & BM_SR_INT);

        // Complete a Bus Master DMA request ONLY on a real error (BM_SR_ERR or
        // ATA ERR/DWF when !BSY) OR when Bus Master latched BM_SR_INT with the
        // drive no longer BSY. Ignore unrelated/spurious IRQs regardless of
        // whether ATA reports BSY or DRDY while BM_SR_INT is unset.
        if (!bm_err && !ata_err) {
            if (!bm_int || (state & IDE_SR_BSY))
                return;
        }
        payload |= ((u32)bm_status << 8);
    }

    completion_complete(&icomp->comp, payload);
}

void ide_delay(void) {
    irqsave_t saved = irqsave();
    task_sleep(1);
    irqrestore(saved);
}

void ide_error(ide_ctrl_t *ctrl) {
    u8 error = inb(ctrl->iobase + IDE_ERR);

    if (error & IDE_ER_BBK)
        LOGK("bad block\n");
    if (error & IDE_ER_UNC)
        LOGK("uncorrectable data\n");
    if (error & IDE_ER_MC)
        LOGK("media change\n");
    if (error & IDE_ER_IDNF)
        LOGK("id not found\n");
    if (error & IDE_ER_MCR)
        LOGK("media change requested\n");
    if (error & IDE_ER_ABRT)
        LOGK("abort\n");
    if (error & IDE_ER_TK0NF)
        LOGK("track 0 not found\n");
    if (error & IDE_ER_AMNF)
        LOGK("address mark not found\n");
}

static err_t ide_wait_status(ide_ctrl_t *ctrl, u8 mask, int timeout_ms, bool check_err) {
    u32 expires = (u32)timer_expire_jiffies((u32)timeout_ms);

    while (true) {
        u8 state = inb(ctrl->iobase + IDE_ALT_STATUS);

        if (!(state & IDE_SR_BSY)) {
            if (check_err && (state & (IDE_SR_ERR | IDE_SR_DWF))) {
                ide_error(ctrl);
                return -EIO;
            }
            if ((state & mask) == mask)
                return EOK;
        }

        if (timeout_ms > 0 && timer_is_expires(expires)) {
            LOGK("ide busy wait timeout (status=0x%02x mask=0x%02x)\n", state, mask);
            return -ETIME;
        }

        ide_delay();
    }
}

err_t ide_busy_wait(ide_ctrl_t *ctrl, u8 mask, int timeout_ms) {
    return ide_wait_status(ctrl, mask, timeout_ms, true);
}

err_t ide_reset_controller(ide_ctrl_t *ctrl) {
    ide_completion_t *icomp = &completions[ctrl - controllers];

    // Software reset clears drive selection back to drive 0 and aborts any
    // in-flight command. Keep completion disarmed and mask ATA IRQ during SRST.
    irqsave_t saved = irqsave();
    icomp->dma = false;
    completion_disarm(&icomp->comp);
    ctrl->active = NULL;
    ctrl->devsel = 0xFF;
    outb(ctrl->iobase + IDE_CONTROL, IDE_CTRL_SRST | IDE_CTRL_NIEN);
    irqrestore(saved);

    ide_delay();

    outb(ctrl->iobase + IDE_CONTROL, ctrl->control);
    ide_delay();

    // Wait for BSY to clear without recursing back into ide_reset_controller.
    err_t ret = ide_wait_status(ctrl, IDE_SR_NULL, IDE_TIMEOUT, false);

    // Clear any latched interrupt status before handing the controller back.
    (void)inb(ctrl->iobase + IDE_STATUS);
    return ret;
}

void ide_select_device(ide_disk_t *disk, u8 devsel) {
    ide_ctrl_t *ctrl = disk->ctrl;
    if (ctrl->active == disk && ctrl->devsel == devsel)
        return;

    outb(ctrl->iobase + IDE_HDDEVSEL, devsel);
    ctrl->active = disk;
    ctrl->devsel = devsel;
}

void ide_select_drive(ide_disk_t *disk) {
    ide_select_device(disk, disk->selector);
}

void ide_select_sector(ide_disk_t *disk, u32 lba, u8 count) {
    ide_ctrl_t *ctrl = disk->ctrl;

    // functional reg
    outb(ctrl->iobase + IDE_FEATURE, 0);

    // 0x1F2 <- count
    outb(ctrl->iobase + IDE_SECTOR, count);

    // LBA address 0-23
    outb(ctrl->iobase + IDE_LBA_LOW, lba & 0xFF);
    outb(ctrl->iobase + IDE_LBA_MID, (lba >> 8) & 0xFF);
    outb(ctrl->iobase + IDE_LBA_HIGH, (lba >> 16) & 0xFF);
}

err_t ide_probe_device(ide_disk_t *disk) {
    outb(disk->ctrl->iobase + IDE_HDDEVSEL, disk->selector & IDE_SEL_MASK);
    ide_delay();

    outb(disk->ctrl->iobase + IDE_SECTOR, 0x55);
    outb(disk->ctrl->iobase + IDE_CHS_SECTOR, 0xAA);

    outb(disk->ctrl->iobase + IDE_SECTOR, 0xAA);
    outb(disk->ctrl->iobase + IDE_CHS_SECTOR, 0x55);

    outb(disk->ctrl->iobase + IDE_SECTOR, 0x55);
    outb(disk->ctrl->iobase + IDE_CHS_SECTOR, 0xAA);

    u8 sector_count = inb(disk->ctrl->iobase + IDE_SECTOR);
    u8 sector_index = inb(disk->ctrl->iobase + IDE_CHS_SECTOR);

    if (sector_count == 0x55 && sector_index == 0xAA)
        return EOK;
    return -EIO;
}

int ide_interface_type(ide_disk_t *disk) {
    outb(disk->ctrl->iobase + IDE_COMMAND, IDE_CMD_DIAGNOSTIC);
    if (ide_busy_wait(disk->ctrl, IDE_SR_NULL, IDE_TIMEOUT) < EOK)
        return IDE_INTERFACE_UNKNOWN;

    outb(disk->ctrl->iobase + IDE_HDDEVSEL, disk->selector & IDE_SEL_MASK);
    ide_delay();

    u8 sector_count = inb(disk->ctrl->iobase + IDE_SECTOR);
    u8 sector_index = inb(disk->ctrl->iobase + IDE_LBA_LOW);
    if (sector_count != 1 || sector_index != 1)
        return IDE_INTERFACE_UNKNOWN;

    u8 cylinder_low = inb(disk->ctrl->iobase + IDE_CHS_CYL);
    u8 cylinder_high = inb(disk->ctrl->iobase + IDE_CHS_CYH);
    u8 state = inb(disk->ctrl->iobase + IDE_STATUS);

    if (cylinder_low == 0x14 && cylinder_high == 0xeb)
        return IDE_INTERFACE_ATAPI;

    if (cylinder_low == 0 && cylinder_high == 0 && state != 0)
        return IDE_INTERFACE_ATA;

    return IDE_INTERFACE_UNKNOWN;
}

void ide_fixstrings(char *buf, u32 len) {
    for (size_t i = 0; i < len; i += 2) {
        register char ch = buf[i];
        buf[i] = buf[i + 1];
        buf[i + 1] = ch;
    }

    buf[len - 1] = '\0';
}

err_t ide_identify(ide_disk_t *disk, u16 *buf) {
    LOGK("identifing disk %s...\n", disk->name);
    ide_ctrl_t *ctrl = disk->ctrl;

    mutex_lock(&ctrl->lock);
    ide_select_drive(disk);

    int ret = EOK;

    outb(ctrl->iobase + IDE_COMMAND, IDE_CMD_IDENTIFY);
    if ((ret = ide_busy_wait(ctrl, IDE_SR_NULL, IDE_TIMEOUT)) < EOK)
        goto rollback;

    ide_params_t *params = (ide_params_t *)buf;
    ide_pio_read_sector(disk, buf);

    ide_fixstrings((char *)params->serial, sizeof(params->serial));
    LOGK("disk %s serial number %s\n", disk->name, params->serial);

    ide_fixstrings((char *)params->firmware, sizeof(params->firmware));
    LOGK("disk %s firmware version %s\n", disk->name, params->firmware);

    ide_fixstrings((char *)params->model, sizeof(params->model));
    LOGK("disk %s model number %s\n", disk->name, params->model);

    if (params->total_lba == 0) {
        ret = -EIO;
        goto rollback;
    }
    LOGK("disk %s total lba %d\n", disk->name, params->total_lba);

    disk->total_lba = params->total_lba;
    disk->cylinders = params->cylinders;
    disk->heads = params->heads;
    disk->sectors = params->sectors;
    disk->dma = ctrl->iotype == IDE_TYPE_DMA && ide_dma_drive_capable(disk) && !!(params->mdma_mode & 0x7);
    if (ctrl->iotype == IDE_TYPE_DMA && !disk->dma)
        LOGK("disk %s fallback to PIO\n", disk->name);
    ret = EOK;

rollback:
    mutex_unlock(&ctrl->lock);
    return ret;
}

void ide_part_init(ide_disk_t *disk, u16 *buf) {
    if (!disk->total_lba)
        return;

    ide_pio_read(disk, buf, 1, 0, 0);

    boot_sector_t *boot = (boot_sector_t *)buf;

    for (size_t i = 0; i < IDE_PART_NR; i++) {
        part_entry_t *entry = &boot->entry[i];
        ide_part_t *part = &disk->parts[i];

        if (!entry->count)
            continue;

        sprintf(part->name, "%s%d", disk->name, i + 1);
        LOGK("part %s \n", part->name);
        LOGK("      bootable %d\n", entry->bootable);
        LOGK("      start lba %d\n", entry->start);
        LOGK("      count %d\n", entry->count);
        LOGK("      system 0x%x\n", entry->system);

        part->disk = disk;
        part->count = entry->count;
        part->system = entry->system;
        part->start = entry->start;

        if (entry->system == PART_FS_EXTENDED) {
            LOGK("Unsupported extended partition!!!\n");

            boot_sector_t *eboot = (boot_sector_t *)(buf + SECTOR_SIZE);
            ide_pio_read(disk, (void *)eboot, 1, entry->start, 0);

            for (size_t j = 0; j < IDE_PART_NR; j++) {
                part_entry_t *eentry = &eboot->entry[j];
                if (!eentry->count)
                    continue;

                LOGK("part %d extend %d\n", i, j);
                LOGK("      bootable %d\n", eentry->bootable);
                LOGK("      start lba %d\n", eentry->start + entry->start);
                LOGK("      count %d\n", eentry->count);
                LOGK("      system 0x%x\n", eentry->system);
            }
        }
    }
}

void ide_ctrl_init(void) {
    int iotype = IDE_TYPE_PIO;
    u16 bmbase = 0;

    pci_device_t *device = pci_find_device_by_class(PCI_CLASS_STORAGE_IDE);

    if (device && ide_bus_master_capable(device) && ide_legacy_compat_mode(device) && ide_find_bus_master_base(device, &bmbase)) {
        LOGK("find dev 0x%x bus master io bar 0x%x\n", device, bmbase);

        pci_enable_busmastering(device);

        iotype = IDE_TYPE_DMA;
    } else if (device) {
        LOGK("PCI IDE controller fallback to PIO (mode or bus master unsupported)\n");
    }

    u16 *buf = (u16 *)alloc_kpage(1);
    for (size_t cidx = 0; cidx < IDE_CTRL_NR; cidx++) {
        ide_ctrl_t *ctrl = &controllers[cidx];
        ide_completion_t *icomp = &completions[cidx];

        sprintf(ctrl->name, "ide%u", cidx);
        mutex_init(&ctrl->lock);
        completion_init(&icomp->comp);
        icomp->dma = false;

        ctrl->active = NULL;
        ctrl->devsel = 0xFF;
        ctrl->iotype = iotype;
        ctrl->bmbase = bmbase + cidx * 8;

        if (cidx) {
            ctrl->iobase = IDE_IOBASE_SECONDARY;
        } else {
            ctrl->iobase = IDE_IOBASE_PRIMARY;
        }

        // IDE_CONTROL is write-only (reading that port returns IDE_ALT_STATUS).
        ctrl->control = IDE_CTRL_HD15;
        outb(ctrl->iobase + IDE_CONTROL, ctrl->control);

        for (size_t didx = 0; didx < IDE_DISK_NR; didx++) {
            ide_disk_t *disk = &ctrl->disks[didx];
            sprintf(disk->name, "hd%c", 'a' + cidx * 2 + didx);

            disk->ctrl = ctrl;

            if (didx) {
                disk->master = false;
                disk->selector = IDE_LBA_SLAVE;
            } else {
                disk->master = true;
                disk->selector = IDE_LBA_MASTER;
            }
            disk->dma = false;

            if (ide_probe_device(disk) < 0) {
                LOGK("IDE device %s not exists...\n", disk->name);
                continue;
            }

            disk->interface = ide_interface_type(disk);
            LOGK("IDE device %s type %d...\n", disk->name, disk->interface);
            if (disk->interface == IDE_INTERFACE_UNKNOWN)
                continue;

            if (disk->interface == IDE_INTERFACE_ATA) {
                ide_identify(disk, buf);
                ide_part_init(disk, buf);
            } else if (disk->interface == IDE_INTERFACE_ATAPI) {
                LOGK("Disk %s interface is ATAPI\n", disk->name);
            }
        }
    }
    free_kpage((u32)buf, 1);
}

static const device_ops_t ide_pio_ops = {
    .ioctl = ide_pio_ioctl,
    .read = ide_pio_read,
    .write = ide_pio_write,
};

static const device_ops_t ide_udma_ops = {
    .ioctl = ide_pio_ioctl,
    .read = ide_udma_read,
    .write = ide_udma_write,
};

static const device_ops_t ide_part_ops = {
    .ioctl = ide_pio_part_ioctl,
    .read = ide_pio_part_read,
    .write = ide_pio_part_write,
};

void ide_install(void) {
    for (size_t cidx = 0; cidx < IDE_CTRL_NR; cidx++) {
        ide_ctrl_t *ctrl = &controllers[cidx];
        for (size_t didx = 0; didx < IDE_DISK_NR; didx++) {
            ide_disk_t *disk = &ctrl->disks[didx];

            if (!disk->total_lba)
                continue;
            const device_ops_t *disk_ops = disk->dma ? &ide_udma_ops : &ide_pio_ops;
            if (disk->interface == IDE_INTERFACE_ATA) {
                dev_t dev = device_install(
                    DEV_BLOCK, DEV_IDE_DISK,
                    disk, disk->name, 0,
                    disk_ops);

                for (size_t i = 0; i < IDE_PART_NR; i++) {
                    ide_part_t *part = &disk->parts[i];
                    if (!part->count)
                        continue;
                    device_install(
                        DEV_BLOCK, DEV_IDE_PART,
                        part, part->name, dev,
                        &ide_part_ops);
                }
            }
        }
    }
}

void ide_init(void) {
    LOGK("ide init...\n");

    set_interrupt_handler(IRQ_HARDDISK, ide_handler);
    set_interrupt_handler(IRQ_HARDDISK2, ide_handler);
    set_interrupt_mask(IRQ_HARDDISK, true);
    set_interrupt_mask(IRQ_HARDDISK2, true);
    set_interrupt_mask(IRQ_CASCADE, true);

    ide_ctrl_init();

    ide_install();
}

#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/wait_test.h>

int ide_test_all_idle(void) {
    irqsave_t saved = irqsave();
    for (size_t i = 0; i < IDE_CTRL_NR; i++) {
        ide_ctrl_t *ctrl = &controllers[i];
        ide_completion_t *icomp = &completions[i];
        if (ctrl->lock.holder != NULL ||
            icomp->dma ||
            completion_armed(&icomp->comp) ||
            completion_done(&icomp->comp) ||
            !wait_queue_empty(&icomp->comp.waiters)) {
            irqrestore(saved);
            return -EBUSY;
        }
    }
    irqrestore(saved);
    return EOK;
}
#endif
