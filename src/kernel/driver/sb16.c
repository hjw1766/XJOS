#include <xjos/types.h>
#include <xjos/syscall.h>
#include <xjos/interrupt.h>
#include <xjos/memory.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/string.h>
#include <xjos/task.h>
#include <xjos/stdlib.h>
#include <xjos/mutex.h>
#include <xjos/completion.h>
#include <xjos/timer.h>
#include <xjos/errno.h>
#include <hardware/io.h>
#include <hardware/sb16.h>
#include <hardware/isa.h>
#include <drivers/device.h>
#include <fs/buffer.h>
#include <fs/stat.h>
#include <fs/fs.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#define SB_MIXER 0x224      // DSP 混合器端口
#define SB_MIXER_DATA 0x225 // DSP 混合器数据端口
#define SB_RESET 0x226      // DSP 重置
#define SB_READ 0x22A       // DSP 读
#define SB_WRITE 0x22C      // DSP 写
#define SB_STATE 0x22E      // DSP 读状态 (8-bit IRQ ack)
#define SB_INTR16 0x22F     // DSP 16 位中断响应 (16-bit IRQ ack)

#define CMD_STC 0x40  // Set Time Constant
#define CMD_SOSR 0x41 // Set Output Sample Rate
#define CMD_SISR 0x42 // Set Input Sample Rate

#define CMD_SINGLE_IN8 0xC8   // Transfer mode 8bit input
#define CMD_SINGLE_OUT8 0xC0  // Transfer mode 8bit output
#define CMD_SINGLE_IN16 0xB8  // Transfer mode 16bit input
#define CMD_SINGLE_OUT16 0xB0 // Transfer mode 16bit output

#define CMD_AUTO_IN8 0xCE   // Transfer mode 8bit input auto
#define CMD_AUTO_OUT8 0xC6  // Transfer mode 8bit output auto
#define CMD_AUTO_IN16 0xBE  // Transfer mode 16bit input auto
#define CMD_AUTO_OUT16 0xB6 // Transfer mode 16bit output auto

#define CMD_ON 0xD1      // Turn speaker on
#define CMD_OFF 0xD3     // Turn speaker off
#define CMD_SP8 0xD0     // Stop playing 8 bit channel
#define CMD_RP8 0xD4     // Resume playback of 8 bit channel
#define CMD_SP16 0xD5    // Stop playing 16 bit channel
#define CMD_RP16 0xD6    // Resume playback of 16 bit channel
#define CMD_VERSION 0xE1 // DSP version

#define MODE_MONO8 0x00
#define MODE_STEREO16 0x30

#define STATUS_READ 0x80  // read buffer status
#define STATUS_WRITE 0x80 // write buffer status

#define DMA_BUF_ADDR 0x90000 // 不能跨过64KB边界，必须在0~16MB范围内
#define DMA_BUF_SIZE 0x8000  // 缓冲区长度

#define SAMPLE_RATE 44100 // 采样率

#define SB16_IO_TIMEOUT 1000
#define SB16_WAIT_TIMEOUT 5000
#define SB16_POLL_SPINS 256

typedef struct sb_t {
    completion_t comp;
    mutex_t lock;
    char *addr; // DMA 地址
    u8 mode;    // DMA 模式
    u8 channel; // DMA 通道
} sb_t;

static sb_t sb16;

static void sb_sleep_ms(u32 ms) {
    irqsave_t saved = irqsave();
    task_sleep(ms);
    irqrestore(saved);
}

static void sb_handler(int vector) {
    send_eoi(vector);
    sb_t *sb = &sb16;

    inb(SB_INTR16); // 读取 16 位中断状态寄存器以清除中断
    u8 state = inb(SB_STATE); // 读取 8 位中断状态寄存器以清除中断

    LOGK("SB16 interrupt: state=0x%02x\n", state);
    completion_complete(&sb->comp, state);
}

static err_t sb_reset(sb_t *sb) {
    (void)sb;
    outb(SB_RESET, 1); // 发送复位命令
    sb_sleep_ms(1);
    outb(SB_RESET, 0); // 结束复位

    u32 expire = (u32)timer_expire_jiffies(SB16_IO_TIMEOUT);
    while (true) {
        for (int i = 0; i < SB16_POLL_SPINS; i++) {
            if (inb(SB_STATE) & STATUS_READ) {
                u8 state = inb(SB_READ);
                LOGK("SB16 reset: state=0x%02x\n", state);
                return state == 0xAA ? EOK : -EIO;
            }
        }
        if (timer_is_expires(expire)) {
            LOGK("SB16 reset timeout\n");
            return -ETIME;
        }
        sb_sleep_ms(1);
    }
}

static void sb_intr_irq(sb_t *sb) {
    (void)sb;
    outb(SB_MIXER, 0x80);
    u8 data = inb(SB_MIXER_DATA);
    if (data != 2) {
        outb(SB_MIXER, 0x80);
        outb(SB_MIXER_DATA, 0x2);
    }
}

static err_t sb_out(u8 cmd) {
    u32 expire = (u32)timer_expire_jiffies(SB16_IO_TIMEOUT);
    while (true) {
        for (int i = 0; i < SB16_POLL_SPINS; i++) {
            if (!(inb(SB_WRITE) & STATUS_WRITE)) {
                outb(SB_WRITE, cmd);
                return EOK;
            }
        }
        if (timer_is_expires(expire))
            return -ETIME;
        sb_sleep_ms(1);
    }
}

static void sb_set_volume(u8 level) {
    LOGK("set sb16 volume to 0x%02X\n", level);
    outb(SB_MIXER, 0x22);
    outb(SB_MIXER_DATA, level);
}

static void sb_abort_playback(sb_t *sb) {
    // Mask ISA DMA first so the controller cannot keep reading DMA_BUF_ADDR
    isa_dma_mask(sb->channel, false);
    (void)sb_out(sb->mode == MODE_MONO8 ? CMD_SP8 : CMD_SP16);
    if (sb_reset(sb) == EOK)
        sb_intr_irq(sb);
    inb(SB_INTR16);
    inb(SB_STATE);
    completion_disarm(&sb->comp);
}

static int sb16_ioctl(sb_t *sb, int cmd, void *args, int flags) {
    (void)flags;
    err_t ret = EOK;

    mutex_lock(&sb->lock);
    switch (cmd) {
    case SB16_CMD_ON:
        isa_dma_mask(sb->channel, false);
        completion_disarm(&sb->comp);
        ret = sb_reset(sb); // 重置 DSP
        if (ret == EOK) {
            sb_intr_irq(sb); // 设置中断
            ret = sb_out(CMD_ON); // 打开声霸卡
        }
        break;
    case SB16_CMD_OFF:
        isa_dma_mask(sb->channel, false);
        completion_disarm(&sb->comp);
        ret = sb_out(CMD_OFF); // 关闭声霸卡
        break;
    case SB16_CMD_MONO8:
        isa_dma_mask(sb->channel, false);
        sb->mode = MODE_MONO8;
        sb->channel = 1;
        isa_dma_mask(sb->channel, false);
        isa_dma_reset(sb->channel);
        break;
    case SB16_CMD_STEREO16:
        isa_dma_mask(sb->channel, false);
        sb->mode = MODE_STEREO16;
        sb->channel = 5;
        isa_dma_mask(sb->channel, false);
        isa_dma_reset(sb->channel);
        break;
    case SB16_CMD_VOLUME:
        sb_set_volume((u8)(u32)args);
        break;
    default:
        ret = -EINVAL;
        break;
    }
    mutex_unlock(&sb->lock);
    return ret;
}

static int sb16_write(sb_t *sb, const char *data, size_t size) {
    if (size == 0)
        return 0;
    if (size > DMA_BUF_SIZE)
        return -EINVAL;

    mutex_lock(&sb->lock);

    size_t samples = size;
    if (sb->mode != MODE_MONO8) {
        if (size < 4) {
            mutex_unlock(&sb->lock);
            return -EINVAL;
        }
        samples = size >> 2;
    }

    // Ensure DMA is masked before overwriting the bounce buffer
    isa_dma_mask(sb->channel, false);
    memcpy(sb->addr, data, size);

    isa_dma_reset(sb->channel);
    isa_dma_addr(sb->channel, sb->addr);
    isa_dma_size(sb->channel, size);
    isa_dma_mode(sb->channel, DMA_MODE_SINGLE | DMA_MODE_WRITE);

    // 设置采样率
    err_t ret = sb_out(CMD_SOSR);                  // 44100 = 0xAC44
    if (ret == EOK) ret = sb_out((SAMPLE_RATE >> 8) & 0xFF); // 0xAC
    if (ret == EOK) ret = sb_out(SAMPLE_RATE & 0xFF);        // 0x44

    if (ret == EOK) {
        if (sb->mode == MODE_MONO8) {
            ret = sb_out(CMD_SINGLE_OUT8);
            if (ret == EOK) ret = sb_out(MODE_MONO8);
        } else {
            ret = sb_out(CMD_SINGLE_OUT16);
            if (ret == EOK) ret = sb_out(MODE_STEREO16);
        }
    }

    if (ret < EOK) {
        sb_abort_playback(sb);
        mutex_unlock(&sb->lock);
        return ret;
    }

    // Arm completion before sending transfer length and unmasking DMA
    completion_reinit(&sb->comp);

    ret = sb_out((u8)((samples - 1) & 0xFF));
    if (ret == EOK)
        ret = sb_out((u8)(((samples - 1) >> 8) & 0xFF));
    if (ret < EOK) {
        sb_abort_playback(sb);
        mutex_unlock(&sb->lock);
        return ret;
    }

    isa_dma_mask(sb->channel, true);

    ret = completion_wait(&sb->comp, SB16_WAIT_TIMEOUT, NULL);

    // Always mask DMA before returning so the next write cannot race with hardware
    isa_dma_mask(sb->channel, false);

    if (ret < EOK) {
        LOGK("SB16 playback wait failed: %d\n", ret);
        sb_abort_playback(sb);
        mutex_unlock(&sb->lock);
        return ret;
    }

    mutex_unlock(&sb->lock);
    return (int)size;
}

static int sb16_dev_ioctl(void *dev, int cmd, void *args, int flags) {
    return sb16_ioctl((sb_t *)dev, cmd, args, flags);
}

static int sb16_dev_write(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)idx;
    (void)flags;
    return sb16_write((sb_t *)dev, (const char *)buf, count);
}

static const device_ops_t sb16_ops = {
    .ioctl = sb16_dev_ioctl,
    .write = sb16_dev_write,
};

void sb16_init(void) {
    LOGK("Sound Blaster 16 init...\n");

    sb_t *sb = &sb16;

    sb->addr = (char *)DMA_BUF_ADDR;
    sb->mode = MODE_STEREO16;
    sb->channel = 5;
    mutex_init(&sb->lock);
    completion_init(&sb->comp);

    set_interrupt_handler(IRQ_SB16, sb_handler);
    set_interrupt_mask(IRQ_SB16, true);

    device_install(DEV_CHAR, DEV_SB16, sb, "sb16", 0, &sb16_ops);
}
