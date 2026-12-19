#include <xjos/types.h>
#include <xjos/stdio.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/rtc.h>
#include <xjos/string.h>
#include <xjos/interrupt.h>
#include <hardware/io.h>
#include <xjos/task.h>
#include <xjos/errno.h>
#include <xjos/mutex.h>
#include <xjos/completion.h>
#include <xjos/memory.h>
#include <drivers/device.h>
#include <hardware/isa.h>
#include <xjos/timer.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#define FDT_NONE 0
#define FDT_144M 4
#define FDT_INVALID -1

#define FDC_OUTB_TIMEOUT 1000
#define FDC_INB_TIMEOUT 1000
#define FDC_WAIT_TIMEOUT 10000
#define FDC_MOTOR_WAITING 1     // 这里等待时间实际可能太小，但在模拟器中无关
#define FDC_MOTOR_TIMEOUT 10000 // 超时未使用软盘，则关闭马达
#define FDC_POLL_SPINS 256

#define FDC_DOR 0x3F2  // Digital Output Register
#define FDC_MSR 0x3F4  // Main Status Register (input)
#define FDC_DRS 0x3F4  // Data Rate Select Register (output)
#define FDC_DATA 0x3F5 // Data Register
#define FDC_DIR 0x3F7  // Digital Input Register (input)
#define FDC_CCR 0x3F7  // Configuration Control Register

#define MSR_ACTA 0x1   // 驱动器 0 寻道
#define MSR_ACTB 0x2   // 驱动器 1 寻道
#define MSR_ACTC 0x4   // 驱动器 2 寻道
#define MSR_ACTD 0x8   // 驱动器 3 寻道
#define MSR_BUSY 0x10  // 命令忙
#define MSR_NDMA 0x20  // 0 - 为 DMA 数据传输模式，1 - 为非 DMA 模式
#define MSR_DIO 0x40   // 传输方向：0 - CPU -> FDC，1 - 相反
#define MSR_READY 0x80 // 数据寄存器就绪位

#define DOR_DSEL0 0x1  // 选择驱动器
#define DOR_DSEL1 0x2  // 选择驱动器
#define DOR_NORMAL 0x4 // 常规状态 该位为 0 表示重置
#define DOR_IRQ 0x8    // 中断允许
#define DOR_MOTA 0x10  // 驱动器 0 马达开启
#define DOR_MOTB 0x20  // 驱动器 1 马达开启
#define DOR_MOTC 0x40  // 驱动器 2 马达开启
#define DOR_MOTD 0x80  // 驱动器 3 马达开启

#define DIR_CHANGED 0x80 // 磁盘发生变化

#define CMD_SPECIFY 0x03     // Specify drive timings
#define CMD_WRITE 0xC5       // Write data (+ MT,MFM)
#define CMD_READ 0xE6        // Read data (+ MT,MFM,SK)
#define CMD_RECALIBRATE 0x07 // Recalibrate
#define CMD_SENSEI 0x08      // Sense interrupt status
#define CMD_FORMAT 0x4D      // Format track (+ MFM)
#define CMD_SEEK 0x0F        // Seek track
#define CMD_VERSION 0x10     // FDC version
#define CMD_RESET 0xFE       // FDC Reset

#define FDC_82077 0x90 // Extended uPD765B controller

#define MOTOR_OFF 0
#define MOTOR_DELAY 1
#define MOTOR_ON 2

#define FD_READ 0
#define FD_WRITE 1

#define SECTOR_SIZE 512

#define DMA_BUF_ADDR 0x98000 // 不能跨越 64K 边界 (0x98000..0xA0000 = 32KB)
#define DMA_BUF_SIZE 0x8000

#define RESULT_NR 8

typedef struct fdresult_t {
    u8 st0;
    u8 st1;
    u8 st2;
    u8 st3;
    u8 track;
    u8 head;
    u8 sector;
    u8 size;
} fdresult_t;

typedef struct floppy_t {
    completion_t comp; // 命令完成通知
    timer_t *timer;    // 马达延时关闭定时器
    mutex_t lock;      // 控制器操作互斥锁
    bool ready;

    char name[8];
    int type; // 软盘类型

    u8 dor; // dor registers

    u8 *buf; // DMA 地址

    union {
        u8 tracks;    // 磁道数
        u8 cylinders; // 柱面数
    };
    u8 heads;   // 磁头数
    u8 sectors; // 每磁道扇区数
    u8 gap3;    // GAP3 长度

    u8 drive;   // 磁盘序号
    u8 st0;     //
    u8 track;   // 当前磁道
    u8 motor;   // 马达状态
    u8 changed; // 磁盘发生改变

    union {
        u8 st[RESULT_NR];
        fdresult_t result;
    };

} floppy_t;

// 一个软盘
static floppy_t floppy;

static err_t fd_setup(floppy_t *fd);
static err_t fd_reset(floppy_t *fd);

static void fd_sleep_ms(u32 ms) {
    irqsave_t saved = irqsave();
    task_sleep(ms);
    irqrestore(saved);
}

// 软盘中断处理函数
static void fd_handler(int vector) {
    send_eoi(vector); // 发送中断结束信号；
    LOGK("floppy handler ....\n");

    completion_complete(&floppy.comp, 0);
}

// 获得软盘驱动器类型
static u8 fd_type() {
    u8 type = cmos_read(0x10);
    return (type >> 4) & 0xf; // 高四位表示主软驱
}

static err_t fd_outb(u8 byte) {
    u32 expire = (u32)timer_expire_jiffies(FDC_OUTB_TIMEOUT);
    while (true) {
        for (int i = 0; i < FDC_POLL_SPINS; i++) {
            u8 msr = inb(FDC_MSR) & (MSR_READY | MSR_DIO);
            if (msr == MSR_READY) {
                outb(FDC_DATA, byte);
                return EOK;
            }
        }
        if (timer_is_expires(expire))
            return -ETIME;
        fd_sleep_ms(1);
    }
}

static err_t fd_inb() {
    u32 expire = (u32)timer_expire_jiffies(FDC_INB_TIMEOUT);
    while (true) {
        for (int i = 0; i < FDC_POLL_SPINS; i++) {
            u8 msr = inb(FDC_MSR) & (MSR_READY | MSR_DIO | MSR_BUSY);
            if (msr == (MSR_READY | MSR_DIO | MSR_BUSY))
                return inb(FDC_DATA) & 0xFF;
        }
        if (timer_is_expires(expire))
            return -ETIME;
        fd_sleep_ms(1);
    }
}

// 得到执行的结果
static err_t fd_result(floppy_t *fd, bool sensei) {
    int n = 0;
    u32 expire = (u32)timer_expire_jiffies(FDC_INB_TIMEOUT);

    while (n < 7) {
        u8 msr = inb(FDC_MSR) & (MSR_READY | MSR_DIO | MSR_BUSY);
        if (msr == MSR_READY) {
            break;
        }
        if (msr == (MSR_READY | MSR_DIO | MSR_BUSY)) {
            err_t val = fd_inb();
            if (val < EOK)
                return val;
            fd->st[n++] = (u8)val;
            continue;
        }
        if (timer_is_expires(expire))
            return -ETIME;
        fd_sleep_ms(1);
    }

    if (sensei) {
        // Send a "sense interrupt status" command
        err_t rc = fd_outb(CMD_SENSEI);
        if (rc < EOK)
            return rc;
        err_t st0 = fd_inb();
        if (st0 < EOK)
            return st0;
        err_t track = fd_inb();
        if (track < EOK)
            return track;
        fd->st0 = (u8)st0;
        fd->track = (u8)track;
    }

    // Check for disk changed
    if (inb(FDC_DIR) & DIR_CHANGED)
        fd->changed = true;

    return EOK;
}

static void fd_motor_on(floppy_t *fd) {
    irqsave_t intr = irqsave();

    if (fd->timer) {
        timer_put(fd->timer);
        fd->timer = NULL;
    }

    if (fd->motor != MOTOR_OFF) {
        fd->motor = MOTOR_ON;
        irqrestore(intr);
        return;
    }

    LOGK("fd: motor on\n");

    fd->dor |= (u8)(0x10 << fd->drive);
    outb(FDC_DOR, fd->dor);
    fd->motor = MOTOR_ON;
    irqrestore(intr);

    fd_sleep_ms(FDC_MOTOR_WAITING);
}

static void fd_motor_timeout(timer_t *timer) {
    LOGK("floppy motor off timeout\n");
    floppy_t *fd = timer->arg;
    fd->dor &= (u8)~(0x10 << fd->drive);
    outb(FDC_DOR, fd->dor);
    fd->motor = MOTOR_OFF;
    fd->timer = NULL;
}

static void fd_motor_off(floppy_t *fd) {
    irqsave_t intr = irqsave();

    if (fd->motor == MOTOR_ON) {
        LOGK("floppy motor off delay\n");
        fd->motor = MOTOR_DELAY;
    }
    if (!fd->timer) {
        fd->timer = timer_add(FDC_MOTOR_TIMEOUT, fd_motor_timeout, fd, NULL);
    } else {
        timer_update(fd->timer, FDC_MOTOR_TIMEOUT);
    }

    irqrestore(intr);
}

// 复位 FDC 控制器以终止未完成命令并清除迟到中断源
static err_t fd_reset(floppy_t *fd) {
    LOGK("floppy reset...\n");
    isa_dma_mask(2, false);

    irqsave_t intr = irqsave();
    completion_reinit(&fd->comp);
    outb(FDC_DOR, (u8)(fd->dor & ~DOR_NORMAL));
    irqrestore(intr);

    fd_sleep_ms(1);

    outb(FDC_DOR, fd->dor);
    err_t ret = completion_wait(&fd->comp, FDC_WAIT_TIMEOUT, NULL);
    completion_disarm(&fd->comp);

    // 82077AA reset generates 4 drive status change interrupts; drain with SENSEI.
    for (int i = 0; i < 4; i++) {
        if (fd_outb(CMD_SENSEI) < EOK)
            break;
        if (fd_inb() < EOK)
            break;
        if (fd_inb() < EOK)
            break;
    }

    fd->ready = false;
    fd->track = 0xFF;
    return ret;
}

// 重新校正，将磁道归零
static err_t fd_recalibrate(floppy_t *fd) {
    LOGK("fd: recalibrate\n");

    completion_reinit(&fd->comp);
    err_t ret = fd_outb(CMD_RECALIBRATE);
    if (ret == EOK)
        ret = fd_outb(fd->drive);
    if (ret < EOK) {
        completion_disarm(&fd->comp);
        fd_reset(fd);
        return ret;
    }

    ret = completion_wait(&fd->comp, FDC_WAIT_TIMEOUT, NULL);
    if (ret < EOK) {
        fd_reset(fd);
        return ret;
    }

    ret = fd_result(fd, true);
    if (ret < EOK) {
        fd_reset(fd);
        return ret;
    }
    if ((fd->st0 & 0xE0) != 0x20 || fd->track != 0) {
        LOGK("fd: recalibrate failed, st0 0x%02x track %d\n", fd->st0, fd->track);
        fd_reset(fd);
        return -EIO;
    }
    return EOK;
}

// 设置软盘的控制细节
static err_t fd_specify(floppy_t *fd) {
    LOGK("floppy specify...\n");
    err_t ret = fd_outb(CMD_SPECIFY);
    if (ret == EOK)
        ret = fd_outb(0xDF); // SRT = 3ms, HUT = 240ms
    if (ret == EOK)
        ret = fd_outb(0x02); // HLT = 16ms, ND = 0
    return ret;
}

// 寻道
static err_t fd_seek(floppy_t *fd, u8 track, u8 head) {
    if (fd->track == track)
        return EOK;

    LOGK("fd: seek track %d head %d (current %d)\n", track, head, fd->track);

    completion_reinit(&fd->comp);
    err_t ret = fd_outb(CMD_SEEK);
    if (ret == EOK)
        ret = fd_outb((u8)((head << 2) | fd->drive));
    if (ret == EOK)
        ret = fd_outb(track);
    if (ret < EOK) {
        completion_disarm(&fd->comp);
        fd_reset(fd);
        return ret;
    }

    ret = completion_wait(&fd->comp, FDC_WAIT_TIMEOUT, NULL);
    if (ret < EOK) {
        fd_reset(fd);
        return ret;
    }

    ret = fd_result(fd, true);
    if (ret < EOK) {
        fd_reset(fd);
        return ret;
    }

    if ((fd->st0 & 0xE0) != 0x20 || fd->track != track) {
        LOGK("fd: seek failed, st0 0x%02x, current %d, target %d\n",
             fd->st0, fd->track, track);
        fd_reset(fd);
        return -EIO;
    }

    // 休眠 15 毫秒
    fd_sleep_ms(15);
    return EOK;
}

static void lba2chs(floppy_t *fd, idx_t lba, u8 *track, u8 *head, u8 *sector) {
    *track = (u8)(lba / (fd->heads * fd->sectors));
    *head = (u8)((lba / fd->sectors) % fd->heads);
    *sector = (u8)(lba % fd->sectors + 1);
}

static err_t fd_transfer(floppy_t *fd, bool mode, void *buf, u8 count, idx_t lba) {
    u8 track, head, sector;

    // 转换 lba 到 chs cylinder head sector
    lba2chs(fd, lba, &track, &head, &sector);

    // 当前磁道剩余扇区数
    u8 remaining = (u8)((fd->sectors + 1 - sector) + fd->sectors * (fd->heads - head - 1));

    // 这个地方确实有问题，可能存在读取内容较少，外层做了兼容；
    if (remaining < count)
        count = remaining;

    u32 bytes = (u32)count * SECTOR_SIZE;
    if (bytes == 0 || bytes > DMA_BUF_SIZE)
        return -EINVAL;

    // Perform seek if necessary (DMA channel stays masked while seeking)
    err_t ret = fd_seek(fd, track, head);
    if (ret < EOK)
        return ret;

    // Mask DMA channel before touching the bounce buffer or reprogramming DMA
    isa_dma_mask(2, false);
    if (mode == FD_WRITE)
        memcpy(fd->buf, buf, bytes);

    // Program data rate (500K/s)
    outb(FDC_CCR, 0);

    // 设置 DMA
    isa_dma_reset(2);

    if (mode == FD_READ)
        isa_dma_mode(2, DMA_MODE_SINGLE | DMA_MODE_READ);
    else
        isa_dma_mode(2, DMA_MODE_SINGLE | DMA_MODE_WRITE);

    // Setup DMA transfer
    isa_dma_addr(2, fd->buf);
    isa_dma_size(2, bytes);

    // Arm completion before unmasking DMA and issuing the FDC transfer command
    completion_reinit(&fd->comp);
    isa_dma_mask(2, true);

    // 执行读写请求
    ret = fd_outb(mode == FD_READ ? CMD_READ : CMD_WRITE);
    if (ret == EOK) ret = fd_outb((u8)((head << 2) | fd->drive));
    if (ret == EOK) ret = fd_outb(track);
    if (ret == EOK) ret = fd_outb(head);
    if (ret == EOK) ret = fd_outb(sector);
    if (ret == EOK) ret = fd_outb(0x02); // 512 bytes/sector
    if (ret == EOK) ret = fd_outb(fd->sectors);
    if (ret == EOK) ret = fd_outb(fd->gap3);
    if (ret == EOK) ret = fd_outb(0xFF); // DTL = unused

    if (ret < EOK) {
        isa_dma_mask(2, false);
        completion_disarm(&fd->comp);
        fd_reset(fd);
        return ret;
    }

    ret = completion_wait(&fd->comp, FDC_WAIT_TIMEOUT, NULL);

    // Always mask DMA before reading the bounce buffer or releasing the controller
    isa_dma_mask(2, false);

    if (ret < EOK) {
        fd_reset(fd);
        return ret;
    }

    ret = fd_result(fd, false);
    if (ret < EOK) {
        fd_reset(fd);
        return ret;
    }

    if ((fd->result.st0 & 0xC0) == 0) {
        // Successful transfer
        if (mode == FD_READ)
            memcpy(buf, fd->buf, bytes);
        return EOK;
    } else {
        LOGK("fd: xfer error, st0 %02X st1 %02X st2 %02X THS=%d/%d/%d\n",
             fd->result.st0, fd->result.st1, fd->result.st2,
             fd->result.track, fd->result.head, fd->result.sector);
        fd_reset(fd);
        return -EIO;
    }
}

static err_t fd_rw(floppy_t *fd, bool mode, void *buf, size_t count, idx_t lba) {
    if (count == 0 || count > 0xFF)
        return -EINVAL;
    u32 total = (u32)fd->tracks * fd->heads * fd->sectors;
    if (lba >= total || count > total - lba)
        return -EINVAL;

    mutex_lock(&fd->lock);

    fd_motor_on(fd);

    err_t ret = EOK;
    if (!fd->ready) {
        ret = fd_setup(fd);
        if (ret < EOK)
            goto out;
    }

    ret = fd_transfer(fd, mode, buf, (u8)count, lba);

out:
    fd_motor_off(fd);
    mutex_unlock(&fd->lock);
    return ret;
}

static err_t fd_read(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    (void)flags;
    return fd_rw((floppy_t *)dev, FD_READ, buf, count, lba);
}

static err_t fd_write(void *dev, void *buf, size_t count, idx_t lba, int flags) {
    (void)flags;
    return fd_rw((floppy_t *)dev, FD_WRITE, buf, count, lba);
}

// 磁盘控制
static int fd_ioctl(void *dev, int cmd, void *args, int flags) {
    (void)args;
    (void)flags;
    floppy_t *fd = dev;
    switch (cmd) {
    case DEV_CMD_SECTOR_START:
        return 0;
    case DEV_CMD_SECTOR_SIZE:
        return (int)fd->tracks * fd->heads * fd->sectors;
    default:
        panic("device command %d can't recognize!!!", cmd);
        break;
    }
}

static err_t fd_setup(floppy_t *fd) {
    err_t ret = fd_specify(fd);
    if (ret < EOK)
        return ret;
    ret = fd_recalibrate(fd);
    if (ret < EOK)
        return ret;
    fd->ready = true;
    return EOK;
}

void floppy_init() {
    LOGK("floppy disk init...\n");

    floppy_t *fd = &floppy;
    fd->type = fd_type();
    // 主驱动器不存在
    if (!fd->type) {
        LOGK("floppy drive not exists...\n");
        return;
    }

    strcpy(fd->name, "fda");
    if (fd->type != FDT_144M) {
        LOGK("floppy %s type %d not supported!!!\n", fd->name, fd->type);
        return;
    }

    LOGK("floppy %s 1.44M init...\n", fd->name);

    // 设置中断处理函数，以及中断屏蔽字
    set_interrupt_handler(IRQ_FLOPPY, fd_handler);
    set_interrupt_mask(IRQ_FLOPPY, true);

    mutex_init(&fd->lock);
    completion_init(&fd->comp);

    fd->timer = NULL;
    fd->dor = (DOR_IRQ | DOR_NORMAL);

    fd->buf = (u8 *)DMA_BUF_ADDR;

    fd->tracks = 80;
    fd->heads = 2;
    fd->sectors = 18;
    fd->gap3 = 0x1B;

    fd->drive = 0;
    fd->track = 0xFF;
    fd->motor = MOTOR_OFF;
    fd->changed = 0;
    fd->ready = false;

    device_install(
        DEV_BLOCK, DEV_FLOPPY, fd, fd->name, 0,
        // floppy uses its own narrower signatures; keep the call ABI it had
        // before the ops struct existed
        &(device_ops_t){
            fd_ioctl, fd_read, fd_write});
}
