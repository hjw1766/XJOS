// Host-only Linux/i386 deterministic fault-injection test.
// Links actual normal-build kernel object files:
//   completion.o, wait.o, mutex.o, semaphore.o,
//   ide_core.o, ide_pio.o, ide_dma.o, floppy.o, sb16.o, device.o
// Simulates hardware I/O ports, ISA DMA, PCI, timers and task switching.
// Never accesses physical hardware or real disks.
#include <drivers/device.h>
#include <hardware/ide.h>
#include <hardware/io.h>
#include <hardware/isa.h>
#include <hardware/pci.h>
#include <hardware/sb16.h>
#include <xjos/assert.h>
#include <xjos/completion.h>
#include <xjos/debug.h>
#include <xjos/errno.h>
#include <xjos/interrupt.h>
#include <xjos/memory.h>
#include <xjos/mutex.h>
#include <xjos/string.h>
#include <xjos/task.h>
#include <xjos/timer.h>
#include "../src/kernel/driver/ide_internal.h"

static noreturn void finish(int status) {
    __asm__ volatile("int $0x80" : : "a"(1), "b"(status));
    __builtin_unreachable();
}

static void *sys_mmap2(void *addr, u32 len, int prot, int flags, int fd, u32 pgoff) {
    int ret;
    __asm__ volatile(
        "pushl %%ebp\n\t"
        "movl %7, %%ebp\n\t"
        "int $0x80\n\t"
        "popl %%ebp\n\t"
        : "=a"(ret)
        : "0"(192), "b"(addr), "c"(len), "d"(prot), "S"(flags), "D"(fd), "m"(pgoff)
        : "memory");
    return (void *)ret;
}

#define CHECK(expr) do { if (!(expr)) finish(__LINE__); } while (0)

volatile u32 jiffies = 100;
u32 jiffy = 10;
static bool if_enabled = true;
static task_t main_task, peer_tasks[8];
static task_t *current = &main_task;
static int total_unblocks = 0;
static int total_sleeps = 0;

static void (*irq_handlers[16])(int);
static int eoi_count = 0;

typedef struct sim_timer_slot {
    timer_t timer;
    bool in_use;
} sim_timer_slot_t;
static sim_timer_slot_t sim_timers[16];
static int active_timer_count = 0;

void assertion_failed(char *e, char *f, char *b, int line) {
    (void)e; (void)f; (void)b; (void)line;
    finish(250);
}
void panic(const char *fmt, ...) { (void)fmt; finish(251); }
void debug(char *file, int line, const char *fmt, ...) { (void)file; (void)line; (void)fmt; }
int sprintf(char *buf, const char *fmt, ...) { (void)fmt; buf[0] = 'x'; buf[1] = '\0'; return 1; }

bool get_interrupt_state(void) { return if_enabled; }
irqsave_t irqsave(void) { bool old = if_enabled; if_enabled = false; return old; }
void irqrestore(irqsave_t old) { if_enabled = old; }
void set_interrupt_mask(u32 irq, bool on) { (void)irq; (void)on; }
void send_eoi(int vector) { (void)vector; eoi_count++; }
void set_interrupt_handler(u32 irq, handler_t handler) {
    CHECK(irq < 16);
    irq_handlers[irq] = handler;
}

u32 alloc_kpage(u32 count) { (void)count; finish(248); }
void free_kpage(u32 vaddr, u32 count) { (void)vaddr; (void)count; finish(247); }
u32 get_paddr(u32 vaddr) { return vaddr; }

pci_device_t *pci_find_device_by_class(u32 classcode) { (void)classcode; return NULL; }
void pci_enable_busmastering(pci_device_t *device) { (void)device; }
u32 pci_inl(u8 bus, u8 dev, u8 func, u8 addr) { (void)bus; (void)dev; (void)func; (void)addr; return 0; }

u32 timer_expire_jiffies(u32 expire_ms) { return jiffies + (expire_ms ? ((expire_ms - 1) / jiffy + 1) : 0); }
bool timer_is_expires(u32 expires) { return (int32)(jiffies - expires) > 0; }

timer_t *timer_add(u32 expire_ms, handler_t handler, void *arg, struct task_t *task) {
    for (int i = 0; i < 16; i++) {
        if (!sim_timers[i].in_use) {
            sim_timers[i].in_use = true;
            timer_t *t = &sim_timers[i].timer;
            memset(t, 0, sizeof(*t));
            t->expires = (u32)timer_expire_jiffies(expire_ms);
            t->handler = handler;
            t->arg = arg;
            t->task = task;
            active_timer_count++;
            return t;
        }
    }
    finish(246);
}

void timer_update(timer_t *timer, u32 expire_ms) {
    CHECK(timer != NULL);
    timer->expires = (u32)timer_expire_jiffies(expire_ms);
}

void timer_put(timer_t *timer) {
    for (int i = 0; i < 16; i++) {
        if (&sim_timers[i].timer == timer) {
            CHECK(sim_timers[i].in_use);
            sim_timers[i].in_use = false;
            active_timer_count--;
            return;
        }
    }
    finish(245);
}

static void fire_all_sim_timers(void) {
    for (int i = 0; i < 16; i++) {
        if (sim_timers[i].in_use && sim_timers[i].timer.handler) {
            timer_t *t = &sim_timers[i].timer;
            sim_timers[i].in_use = false;
            active_timer_count--;
            t->active = true;
            t->handler(t);
        }
    }
}

static bool dma_unmasked[8];
static void *dma_addr_val[8];
static u32 dma_size_val[8];
static u8 dma_mode_val[8];
static int dma_reset_cnt[8];

void isa_dma_mask(u8 ch, bool unmasked) { CHECK(ch < 8); dma_unmasked[ch] = unmasked; }
void isa_dma_addr(u8 ch, void *addr) { CHECK(ch < 8); dma_addr_val[ch] = addr; }
void isa_dma_size(u8 ch, u32 size) { CHECK(ch < 8); dma_size_val[ch] = size; }
void isa_dma_mode(u8 ch, u8 mode) { CHECK(ch < 8); dma_mode_val[ch] = mode; }
void isa_dma_reset(u8 ch) { CHECK(ch < 8); dma_reset_cnt[ch]++; }

u8 cmos_read(u8 addr) {
    CHECK(addr == 0x10);
    return 0x40; // primary 1.44M floppy
}

task_t *running_task(void) { return current; }
void task_yield(void) {}
bool task_signal_pending(task_t *task) { (void)task; return false; }

void task_sleep(u32 ms) {
    CHECK(!if_enabled);
    jiffies += (ms / jiffy) + 1;
}

static void (*block_hook)(task_t *task, list_t *blist, int timeout_ms);

void task_unblock(task_t *task, int reason) {
    CHECK(!if_enabled);
    CHECK(task->state == TASK_BLOCKED || task->state == TASK_INTERRUPTIBLE);
    if (task->node.next)
        list_remove(&task->node);
    task->wait_result = reason;
    task->state = TASK_READY;
    total_unblocks++;
}

int task_block(task_t *task, list_t *blist, task_state_t state, int timeout_ms) {
    CHECK(!if_enabled);
    CHECK(task == current && task->state == TASK_RUNNING);
    CHECK(blist != NULL);
    list_push(blist, &task->node);
    task->state = state;
    task->wait_result = EOK;
    total_sleeps++;

    CHECK(block_hook != NULL);
    block_hook(task, blist, timeout_ms);

    CHECK(task->state == TASK_READY);
    CHECK(!task->node.next && !task->node.prev);
    task->state = TASK_RUNNING;
    return task->wait_result;
}

enum sim_hw_mode { HW_NONE = 0, HW_IDE, HW_FLOPPY, HW_SB16 };
static enum sim_hw_mode active_hw = HW_NONE;

#define IDE_BASE 0x1F0
#define IDE_BMBASE 0xC000
static u8 ide_disk_mem[16 * SECTOR_SIZE];
static u8 ide_alt_status = IDE_SR_DRDY;
static u8 ide_irq_status = IDE_SR_DRDY;
static u8 ide_err_reg = 0;
static u8 ide_bm_cmd = 0;
static u8 ide_bm_status = BM_SR_DRV0;
static u32 ide_bm_prd = 0;
static u8 ide_ctrl_reg = 0;
static u8 ide_lba_low, ide_lba_mid, ide_lba_high, ide_sec_cnt, ide_devsel;
static u32 ide_cur_lba = 0;
static u32 ide_sectors_left = 0;
static u8 ide_cur_cmd = 0;
static int ide_srst_count = 0;
static int ide_dma_stop_count = 0;

enum ide_fault_mode {
    IDE_F_DELAYED_IRQ = 0,
    IDE_F_EARLY_IRQ,
    IDE_F_TIMEOUT_SEC2,
    IDE_F_ERR_SEC1,
    IDE_F_DUP_IRQ,
    IDE_F_DMA_SPURIOUS_BSY_OK,
    IDE_F_DMA_SPURIOUS_DRDY_OK,
    IDE_F_DMA_SPURIOUS_NOACT_OK,
    IDE_F_DMA_SPURIOUS_DRDY_TIMEOUT,
    IDE_F_DMA_TRUNCATED_ACT,
    IDE_F_DMA_DUP_IRQ,
    IDE_F_DMA_BM_ERR,
    IDE_F_DMA_ATA_ERR,
    IDE_F_DMA_ATA_ERR_NO_BMINT,
    IDE_F_DMA_TIMEOUT,
};
static enum ide_fault_mode ide_fault = IDE_F_DELAYED_IRQ;
static int ide_sector_idx = 0;

static void fire_ide_irq(u8 status, u8 bm_st) {
    ide_irq_status = status;
    ide_bm_status = (u8)((ide_bm_status & ~(BM_SR_INT | BM_SR_ERR | BM_SR_ACT)) | bm_st);
    irqsave_t s = irqsave();
    irq_handlers[IRQ_HARDDISK](0x20 + IRQ_HARDDISK);
    irqrestore(s);
}

static void ide_exec_dma_data(void) {
    ide_prd_t *prd = (ide_prd_t *)ide_bm_prd;
    u32 len = prd->len & 0xFFFF;
    u8 *mem = (u8 *)prd->addr;
    if (ide_cur_cmd == IDE_CMD_READ_UDMA)
        memcpy(mem, &ide_disk_mem[ide_cur_lba * SECTOR_SIZE], len);
    else if (ide_cur_cmd == IDE_CMD_WRITE_UDMA)
        memcpy(&ide_disk_mem[ide_cur_lba * SECTOR_SIZE], mem, len);
}

static u8 fd_disk_mem[64 * SECTOR_SIZE];
static u8 fd_cmd_buf[16];
static int fd_cmd_len = 0, fd_cmd_expect = 0;
static u8 fd_res_buf[8];
static int fd_res_len = 0, fd_res_pos = 0;
static u8 fd_cur_track = 0, fd_dor_last = 0;
static int fd_reset_count = 0;
static bool fd_in_reset = false, fd_pending_irq = false;

enum fd_fault_mode {
    FD_F_DELAYED_IRQ = 0,
    FD_F_EARLY_IRQ,
    FD_F_SEEK_TIMEOUT,
    FD_F_XFER_TIMEOUT,
    FD_F_XFER_ERROR,
};
static enum fd_fault_mode fd_fault = FD_F_DELAYED_IRQ;

static void fire_fd_irq(void) {
    irqsave_t s = irqsave();
    irq_handlers[IRQ_FLOPPY](0x20 + IRQ_FLOPPY);
    irqrestore(s);
}

static u8 sb_cmd_buf[16];
static int sb_cmd_len = 0, sb_reset_count = 0, sb_stop_count = 0;
static bool sb_reset_ready = false, sb_playback_started = false;
static u16 sb_last_len_param = 0;
static u8 sb_last_cmd = 0;

enum sb_fault_mode { SB_F_DELAYED_IRQ = 0, SB_F_EARLY_IRQ, SB_F_TIMEOUT };
static enum sb_fault_mode sb_fault = SB_F_DELAYED_IRQ;

static void fire_sb_irq(void) {
    irqsave_t s = irqsave();
    irq_handlers[IRQ_SB16](0x20 + IRQ_SB16);
    irqrestore(s);
}

u8 inb(u16 port) {
    if (active_hw == HW_IDE) {
        if (port == IDE_BASE + IDE_ALT_STATUS) return ide_alt_status;
        if (port == IDE_BASE + IDE_STATUS) return ide_irq_status;
        if (port == IDE_BASE + IDE_ERR) return ide_err_reg;
        if (port == IDE_BMBASE + BM_COMMAND_REG) return ide_bm_cmd;
        if (port == IDE_BMBASE + BM_STATUS_REG) return ide_bm_status;
        return 0;
    }
    if (active_hw == HW_FLOPPY) {
        if (port == 0x3F4)
            return (fd_res_pos < fd_res_len) ? (0x80 | 0x40 | 0x10) : 0x80;
        if (port == 0x3F5) {
            CHECK(fd_res_pos < fd_res_len);
            return fd_res_buf[fd_res_pos++];
        }
        return 0;
    }
    if (active_hw == HW_SB16) {
        if (port == 0x22C) return 0;
        if (port == 0x22E) return sb_reset_ready ? 0x80 : 0x00;
        if (port == 0x22A) { sb_reset_ready = false; return 0xAA; }
        if (port == 0x225) return 0x02;
        return 0;
    }
    return 0;
}

void outb(u16 port, u8 val) {
    if (active_hw == HW_IDE) {
        if (port == IDE_BASE + IDE_SECTOR) { ide_sec_cnt = val; return; }
        if (port == IDE_BASE + IDE_LBA_LOW) { ide_lba_low = val; return; }
        if (port == IDE_BASE + IDE_LBA_MID) { ide_lba_mid = val; return; }
        if (port == IDE_BASE + IDE_LBA_HIGH) { ide_lba_high = val; return; }
        if (port == IDE_BASE + IDE_HDDEVSEL) { ide_devsel = val; return; }
        if (port == IDE_BASE + IDE_CONTROL) {
            if ((val & IDE_CTRL_SRST) && !(ide_ctrl_reg & IDE_CTRL_SRST))
                ide_srst_count++;
            ide_ctrl_reg = val;
            if (!(val & IDE_CTRL_SRST)) {
                ide_alt_status = IDE_SR_DRDY;
                ide_irq_status = IDE_SR_DRDY;
                ide_err_reg = 0;
            }
            return;
        }
        if (port == IDE_BASE + IDE_COMMAND) {
            ide_cur_cmd = val;
            ide_cur_lba = ide_lba_low | ((u32)ide_lba_mid << 8) |
                          ((u32)ide_lba_high << 16) | (((u32)ide_devsel & 0x0F) << 24);
            ide_sectors_left = ide_sec_cnt;
            ide_sector_idx = 0;
            if (val == IDE_CMD_READ) {
                ide_alt_status = IDE_SR_DRDY | IDE_SR_DRQ;
                if (ide_fault == IDE_F_EARLY_IRQ)
                    fire_ide_irq(IDE_SR_DRDY | IDE_SR_DRQ, 0);
            } else if (val == IDE_CMD_WRITE) {
                ide_alt_status = IDE_SR_DRDY | IDE_SR_DRQ;
            }
            return;
        }
        if (port == IDE_BMBASE + BM_COMMAND_REG) {
            bool was_start = !!(ide_bm_cmd & BM_CR_START);
            ide_bm_cmd = val;
            if (was_start && !(val & BM_CR_START)) {
                ide_dma_stop_count++;
                ide_bm_status &= ~BM_SR_ACT;
            }
            if (!was_start && (val & BM_CR_START)) {
                ide_bm_status |= BM_SR_ACT;
                if (ide_fault == IDE_F_EARLY_IRQ) {
                    ide_exec_dma_data();
                    fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
                }
            }
            return;
        }
        if (port == IDE_BMBASE + BM_STATUS_REG) {
            if (val & BM_SR_INT) ide_bm_status &= ~BM_SR_INT;
            if (val & BM_SR_ERR) ide_bm_status &= ~BM_SR_ERR;
            return;
        }
        return;
    }

    if (active_hw == HW_FLOPPY) {
        if (port == 0x3F2) {
            bool was_norm = !!(fd_dor_last & 0x04);
            bool now_norm = !!(val & 0x04);
            fd_dor_last = val;
            if (was_norm && !now_norm) {
                fd_in_reset = true;
                fd_reset_count++;
            } else if (!was_norm && now_norm && fd_in_reset) {
                fd_in_reset = false;
                fd_cur_track = 0;
                fire_fd_irq();
            }
            return;
        }
        if (port == 0x3F5) {
            if (fd_cmd_len == 0) {
                fd_cmd_buf[0] = val;
                fd_cmd_len = 1;
                if (val == 0x03) fd_cmd_expect = 3;
                else if (val == 0x07) fd_cmd_expect = 2;
                else if (val == 0x08) fd_cmd_expect = 1;
                else if (val == 0x0F) fd_cmd_expect = 3;
                else if (val == 0xE6 || val == 0xC5) fd_cmd_expect = 9;
                else finish(244);
            } else {
                fd_cmd_buf[fd_cmd_len++] = val;
            }
            if (fd_cmd_len == fd_cmd_expect) {
                u8 cmd = fd_cmd_buf[0];
                fd_cmd_len = 0;
                fd_res_pos = 0;
                fd_res_len = 0;
                if (cmd == 0x08) {
                    fd_res_buf[0] = 0x20;
                    fd_res_buf[1] = fd_cur_track;
                    fd_res_len = 2;
                } else if (cmd == 0x07) {
                    fd_cur_track = 0;
                    if (fd_fault == FD_F_EARLY_IRQ) fire_fd_irq();
                    else fd_pending_irq = true;
                } else if (cmd == 0x0F) {
                    fd_cur_track = fd_cmd_buf[2];
                    if (fd_fault == FD_F_SEEK_TIMEOUT) fd_pending_irq = false;
                    else if (fd_fault == FD_F_EARLY_IRQ) fire_fd_irq();
                    else fd_pending_irq = true;
                } else if (cmd == 0xE6 || cmd == 0xC5) {
                    u8 track = fd_cmd_buf[2], head = fd_cmd_buf[3], sector = fd_cmd_buf[4];
                    u32 lba = ((u32)track * 2 + head) * 18 + (sector - 1);
                    CHECK(dma_unmasked[2]);
                    if (fd_fault == FD_F_XFER_TIMEOUT) {
                        fd_pending_irq = false;
                    } else {
                        if (cmd == 0xE6)
                            memcpy(dma_addr_val[2], &fd_disk_mem[lba * SECTOR_SIZE], dma_size_val[2]);
                        else
                            memcpy(&fd_disk_mem[lba * SECTOR_SIZE], dma_addr_val[2], dma_size_val[2]);
                        memset(fd_res_buf, 0, 7);
                        fd_res_buf[0] = (fd_fault == FD_F_XFER_ERROR) ? 0x40 : 0x00;
                        fd_res_buf[3] = track; fd_res_buf[4] = head; fd_res_buf[5] = sector;
                        fd_res_len = 7;
                        if (fd_fault == FD_F_EARLY_IRQ) fire_fd_irq();
                        else fd_pending_irq = true;
                    }
                }
            }
        }
        return;
    }

    if (active_hw == HW_SB16) {
        if (port == 0x226) {
            if (val == 0) {
                sb_reset_ready = true;
                sb_reset_count++;
                sb_cmd_len = 0;
                sb_playback_started = false;
            }
            return;
        }
        if (port == 0x22C) {
            if (val == 0xD0 || val == 0xD5) { sb_stop_count++; return; }
            if (val == 0xD1 || val == 0xD3) return;
            sb_cmd_buf[sb_cmd_len++] = val;
            if (sb_cmd_buf[0] == 0x41 && sb_cmd_len == 3) {
                sb_cmd_len = 0;
            } else if ((sb_cmd_buf[0] == 0xC0 || sb_cmd_buf[0] == 0xB0) && sb_cmd_len == 4) {
                sb_last_cmd = sb_cmd_buf[0];
                sb_last_len_param = (u16)(sb_cmd_buf[2] | ((u16)sb_cmd_buf[3] << 8));
                sb_cmd_len = 0;
                sb_playback_started = true;
                if (sb_fault == SB_F_EARLY_IRQ) fire_sb_irq();
            }
        }
    }
}

void outl(u16 port, u32 val) {
    if (active_hw == HW_IDE && port == IDE_BMBASE + BM_PRD_ADDR)
        ide_bm_prd = val;
}

void insw(u16 port, void *buf, u32 count) {
    CHECK(active_hw == HW_IDE && port == IDE_BASE + IDE_DATA && count == SECTOR_SIZE / 2);
    memcpy(buf, &ide_disk_mem[(ide_cur_lba + ide_sector_idx) * SECTOR_SIZE], SECTOR_SIZE);
    ide_sector_idx++;
    if (ide_sector_idx < (int)ide_sectors_left && ide_fault == IDE_F_EARLY_IRQ)
        fire_ide_irq(IDE_SR_DRDY | IDE_SR_DRQ, 0);
}

void outsw(u16 port, const void *buf, u32 count) {
    CHECK(active_hw == HW_IDE && port == IDE_BASE + IDE_DATA && count == SECTOR_SIZE / 2);
    memcpy(&ide_disk_mem[(ide_cur_lba + ide_sector_idx) * SECTOR_SIZE], buf, SECTOR_SIZE);
    ide_sector_idx++;
    if (ide_fault == IDE_F_EARLY_IRQ)
        fire_ide_irq(IDE_SR_DRDY, 0);
}

static completion_t tcomp;
static int comp_mode = 0;

static void comp_block_hook(task_t *task, list_t *blist, int timeout_ms) {
    (void)blist; (void)timeout_ms;
    if (comp_mode == 1) {
        CHECK(completion_complete(&tcomp, 0x1234) == true);
        CHECK(completion_complete(&tcomp, 0x9999) == false);
    } else if (comp_mode == 2) {
        task_unblock(task, -ETIME);
    } else if (comp_mode == 3) {
        task_unblock(task, -ETIME);
        CHECK(completion_complete(&tcomp, 0xABCD) == true);
    }
}

static void test_completion_suite(void) {
    completion_init(&tcomp);
    block_hook = comp_block_hook;
    for (int iter = 0; iter < 50; iter++) {
        bool start_if = (iter & 1) != 0;
        if_enabled = start_if;

        completion_reinit(&tcomp);
        CHECK(completion_complete(&tcomp, 0x42) == true);
        CHECK(completion_complete(&tcomp, 0x99) == false);
        u32 res = 0;
        int sleeps_before = total_sleeps;
        CHECK(completion_wait(&tcomp, 1000, &res) == EOK);
        CHECK(res == 0x42 && total_sleeps == sleeps_before && !completion_armed(&tcomp) && !completion_done(&tcomp));
        CHECK(if_enabled == start_if);

        comp_mode = 1;
        completion_reinit(&tcomp);
        int unblocks_before = total_unblocks;
        CHECK(completion_wait(&tcomp, 1000, &res) == EOK);
        CHECK(res == 0x1234 && total_unblocks == unblocks_before + 1 && if_enabled == start_if);

        comp_mode = 2;
        completion_reinit(&tcomp);
        CHECK(completion_wait(&tcomp, 500, &res) == -ETIME);
        CHECK(completion_complete(&tcomp, 0xDEAD) == false && if_enabled == start_if);

        comp_mode = 3;
        completion_reinit(&tcomp);
        unblocks_before = total_unblocks;
        CHECK(completion_wait(&tcomp, 500, &res) == EOK);
        CHECK(res == 0xABCD && total_unblocks == unblocks_before + 1 && if_enabled == start_if);

        completion_reinit(&tcomp);
        CHECK(completion_wait(&tcomp, 0, &res) == -ETIME);
        completion_reinit(&tcomp);
        CHECK(completion_wait(&tcomp, -2, &res) == -EINVAL && if_enabled == start_if);
    }
}

static void ide_block_hook(task_t *task, list_t *blist, int timeout_ms) {
    (void)blist; (void)timeout_ms;
    if (ide_cur_cmd == IDE_CMD_READ || ide_cur_cmd == IDE_CMD_WRITE) {
        if (ide_fault == IDE_F_TIMEOUT_SEC2 && ide_sector_idx == 2) {
            task_unblock(task, -ETIME);
            return;
        }
        if (ide_fault == IDE_F_ERR_SEC1 && ide_sector_idx == 1) {
            ide_err_reg = IDE_ER_UNC;
            fire_ide_irq(IDE_SR_DRDY | IDE_SR_ERR, 0);
            return;
        }
        if (ide_fault == IDE_F_DUP_IRQ) {
            fire_ide_irq(IDE_SR_DRDY | IDE_SR_DRQ, 0);
            fire_ide_irq(IDE_SR_ERR, 0);
            return;
        }
        fire_ide_irq(IDE_SR_DRDY | IDE_SR_DRQ, 0);
        return;
    }
    if (ide_fault == IDE_F_DMA_TIMEOUT) { task_unblock(task, -ETIME); return; }
    if (ide_fault == IDE_F_DMA_SPURIOUS_BSY_OK) {
        // BSY + ACT, no BM_SR_INT, no BM_SR_ERR -> must keep waiting!
        fire_ide_irq(IDE_SR_BSY, BM_SR_ACT);
        CHECK(task->state == TASK_BLOCKED && completion_armed(&completions[0].comp));
        ide_exec_dma_data();
        fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
        return;
    }
    if (ide_fault == IDE_F_DMA_SPURIOUS_DRDY_OK) {
        // DRDY + ACT, no BM_SR_INT, no BM_SR_ERR -> must keep waiting!
        fire_ide_irq(IDE_SR_DRDY, BM_SR_ACT);
        CHECK(task->state == TASK_BLOCKED && completion_armed(&completions[0].comp));
        ide_exec_dma_data();
        fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
        return;
    }
    if (ide_fault == IDE_F_DMA_SPURIOUS_NOACT_OK) {
        // DRDY + !ACT, no BM_SR_INT, no BM_SR_ERR -> still no completion evidence!
        fire_ide_irq(IDE_SR_DRDY, 0);
        CHECK(task->state == TASK_BLOCKED && completion_armed(&completions[0].comp));
        ide_exec_dma_data();
        fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
        return;
    }
    if (ide_fault == IDE_F_DMA_SPURIOUS_DRDY_TIMEOUT) {
        // Spurious DRDY + ACT IRQ followed by no real completion -> must time out!
        fire_ide_irq(IDE_SR_DRDY, BM_SR_ACT);
        CHECK(task->state == TASK_BLOCKED && completion_armed(&completions[0].comp));
        task_unblock(task, -ETIME);
        return;
    }
    if (ide_fault == IDE_F_DMA_TRUNCATED_ACT) {
        // BM_SR_INT set while BM_SR_ACT still set (short/incomplete PRD) -> must return -EIO!
        fire_ide_irq(IDE_SR_DRDY, BM_SR_INT | BM_SR_ACT);
        return;
    }
    if (ide_fault == IDE_F_DMA_DUP_IRQ) {
        ide_exec_dma_data();
        fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
        // Duplicate IRQ with bogus ERR bit must be ignored
        fire_ide_irq(IDE_SR_ERR, BM_SR_INT);
        return;
    }
    if (ide_fault == IDE_F_DMA_BM_ERR) { fire_ide_irq(IDE_SR_DRDY, BM_SR_INT | BM_SR_ERR); return; }
    if (ide_fault == IDE_F_DMA_ATA_ERR) { ide_err_reg = IDE_ER_ABRT; fire_ide_irq(IDE_SR_DRDY | IDE_SR_ERR, BM_SR_INT); return; }
    if (ide_fault == IDE_F_DMA_ATA_ERR_NO_BMINT) { ide_err_reg = IDE_ER_UNC; fire_ide_irq(IDE_SR_DRDY | IDE_SR_ERR, BM_SR_ACT); return; }
    ide_exec_dma_data();
    fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
}

static void test_ide_suite(void) {
    active_hw = HW_IDE;
    block_hook = ide_block_hook;
    set_interrupt_handler(IRQ_HARDDISK, ide_handler);

    ide_ctrl_t *ctrl = &controllers[0];
    memset(ctrl, 0, sizeof(*ctrl));
    mutex_init(&ctrl->lock);
    completion_init(&completions[0].comp);
    completions[0].dma = false;
    ctrl->iobase = IDE_BASE;
    ctrl->bmbase = IDE_BMBASE;
    ctrl->iotype = IDE_TYPE_DMA;
    ctrl->control = IDE_CTRL_HD15;
    ctrl->devsel = 0xFF;

    ide_disk_t *disk = &ctrl->disks[0];
    disk->ctrl = ctrl; disk->master = true; disk->selector = IDE_LBA_MASTER;
    disk->dma = true; disk->total_lba = 16;

    for (u32 i = 0; i < sizeof(ide_disk_mem); i++)
        ide_disk_mem[i] = (u8)((i * 37 + 11) & 0xFF);

    static u8 buf[4 * SECTOR_SIZE] __attribute__((aligned(4096)));
    static u8 wbuf[4 * SECTOR_SIZE] __attribute__((aligned(4096)));

    enum ide_fault_mode pio_ok[] = { IDE_F_DELAYED_IRQ, IDE_F_EARLY_IRQ, IDE_F_DUP_IRQ };
    for (int m = 0; m < 3; m++) {
        if_enabled = (m & 1) != 0;
        ide_fault = pio_ok[m];
        memset(buf, 0, sizeof(buf));
        CHECK(ide_pio_read(disk, buf, 4, 2, 0) == EOK);
        CHECK(memcmp(buf, &ide_disk_mem[2 * SECTOR_SIZE], 4 * SECTOR_SIZE) == 0);
        CHECK(!completion_armed(&completions[0].comp) && if_enabled == ((m & 1) != 0));
    }

    for (int i = 0; i < 4 * SECTOR_SIZE; i++) wbuf[i] = (u8)(0xA0 ^ (i & 0xFF));
    ide_fault = IDE_F_DELAYED_IRQ;
    CHECK(ide_pio_write(disk, wbuf, 4, 6, 0) == EOK);
    CHECK(memcmp(&ide_disk_mem[6 * SECTOR_SIZE], wbuf, 4 * SECTOR_SIZE) == 0);
    ide_fault = IDE_F_EARLY_IRQ;
    for (int i = 0; i < 4 * SECTOR_SIZE; i++) wbuf[i] = (u8)(0x55 ^ (i & 0xFF));
    CHECK(ide_pio_write(disk, wbuf, 4, 6, 0) == EOK);
    CHECK(memcmp(&ide_disk_mem[6 * SECTOR_SIZE], wbuf, 4 * SECTOR_SIZE) == 0);

    int resets = ide_srst_count;
    ide_fault = IDE_F_TIMEOUT_SEC2;
    CHECK(ide_pio_read(disk, buf, 4, 2, 0) == -ETIME);
    CHECK(ide_srst_count == resets + 1 && ctrl->active == NULL && ctrl->devsel == 0xFF && ide_ctrl_reg == IDE_CTRL_HD15);
    fire_ide_irq(IDE_SR_DRDY, 0);
    CHECK(!completion_done(&completions[0].comp));
    ide_fault = IDE_F_DELAYED_IRQ;
    CHECK(ide_pio_read(disk, buf, 4, 2, 0) == EOK);

    resets = ide_srst_count;
    ide_fault = IDE_F_ERR_SEC1;
    CHECK(ide_pio_read(disk, buf, 4, 2, 0) == -EIO && ide_srst_count == resets + 1);
    ide_fault = IDE_F_DELAYED_IRQ;
    CHECK(ide_pio_read(disk, buf, 4, 2, 0) == EOK);

    // DMA READ & WRITE across early IRQ, delayed IRQ, dup IRQ, and all 3 spurious IRQ patterns
    enum ide_fault_mode dma_ok[] = {
        IDE_F_EARLY_IRQ,
        IDE_F_DELAYED_IRQ,
        IDE_F_DMA_DUP_IRQ,
        IDE_F_DMA_SPURIOUS_BSY_OK,
        IDE_F_DMA_SPURIOUS_DRDY_OK,
        IDE_F_DMA_SPURIOUS_NOACT_OK,
    };
    for (int m = 0; m < 6; m++) {
        if_enabled = (m & 1) != 0;
        ide_fault = dma_ok[m];
        memset(buf, 0, 2 * SECTOR_SIZE);
        CHECK(ide_udma_read(disk, buf, 2, 4, 0) == EOK);
        CHECK(memcmp(buf, &ide_disk_mem[4 * SECTOR_SIZE], 2 * SECTOR_SIZE) == 0);
        CHECK(!(ide_bm_cmd & BM_CR_START) && !completions[0].dma && !completion_armed(&completions[0].comp));
        CHECK(if_enabled == ((m & 1) != 0));

        for (int i = 0; i < 2 * SECTOR_SIZE; i++) wbuf[i] = (u8)((i * 13 + m * 17 + 7) & 0xFF);
        CHECK(ide_udma_write(disk, wbuf, 2, 10, 0) == EOK);
        CHECK(memcmp(&ide_disk_mem[10 * SECTOR_SIZE], wbuf, 2 * SECTOR_SIZE) == 0);
        CHECK(!(ide_bm_cmd & BM_CR_START) && !completions[0].dma && !completion_armed(&completions[0].comp));
        CHECK(if_enabled == ((m & 1) != 0));
    }

    // Timeout -> stop DMA + reset controller + late IRQ ignored
    int stops = ide_dma_stop_count;
    resets = ide_srst_count;
    ide_fault = IDE_F_DMA_TIMEOUT;
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == -ETIME);
    CHECK(ide_dma_stop_count == stops + 1 && !(ide_bm_cmd & BM_CR_START) && ide_srst_count == resets + 1);
    fire_ide_irq(IDE_SR_DRDY, BM_SR_INT);
    CHECK(!completion_done(&completions[0].comp));

    // After timeout+reset: next READ and WRITE receive spurious DRDY+ACT / BSY+ACT IRQs!
    // Must reject the spurious IRQs, wait for true completion, and verify all 1024 bytes!
    ide_fault = IDE_F_DMA_SPURIOUS_DRDY_OK;
    memset(buf, 0, 2 * SECTOR_SIZE);
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == EOK);
    CHECK(memcmp(buf, &ide_disk_mem[4 * SECTOR_SIZE], 2 * SECTOR_SIZE) == 0);
    CHECK(!(ide_bm_cmd & BM_CR_START) && !completions[0].dma);

    memset(wbuf, 0x77, 2 * SECTOR_SIZE);
    CHECK(ide_udma_write(disk, wbuf, 2, 10, 0) == EOK);
    CHECK(memcmp(&ide_disk_mem[10 * SECTOR_SIZE], wbuf, 2 * SECTOR_SIZE) == 0);
    CHECK(!(ide_bm_cmd & BM_CR_START) && !completions[0].dma);

    // Spurious DRDY+ACT IRQ followed by timeout -> must NOT return EOK; must stop DMA & reset!
    stops = ide_dma_stop_count;
    resets = ide_srst_count;
    ide_fault = IDE_F_DMA_SPURIOUS_DRDY_TIMEOUT;
    memset(buf, 0, 2 * SECTOR_SIZE);
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == -ETIME);
    CHECK(ide_dma_stop_count == stops + 1 && !(ide_bm_cmd & BM_CR_START) && ide_srst_count == resets + 1);

    // Truncated/short DMA (BM_SR_INT with BM_SR_ACT still set) -> must return -EIO!
    ide_fault = IDE_F_DMA_TRUNCATED_ACT;
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == -EIO && !(ide_bm_cmd & BM_CR_START));

    // Real BM_SR_ERR, ATA ERR (with BM_SR_INT), and ATA ERR (even without BM_SR_INT!) -> never swallowed!
    ide_fault = IDE_F_DMA_BM_ERR;
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == -EIO && !(ide_bm_cmd & BM_CR_START));
    ide_fault = IDE_F_DMA_ATA_ERR;
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == -EIO && !(ide_bm_cmd & BM_CR_START));
    ide_fault = IDE_F_DMA_ATA_ERR_NO_BMINT;
    CHECK(ide_udma_read(disk, buf, 2, 4, 0) == -EIO && !(ide_bm_cmd & BM_CR_START));
    CHECK(ide_udma_read(disk, buf + 3584, 2, 4, 0) == -EINVAL);

    ide_fault = IDE_F_DELAYED_IRQ;
    memset(buf, 0, 2 * SECTOR_SIZE);
    CHECK(ide_udma_read(disk, buf, 2, 10, 0) == EOK);
    CHECK(memcmp(buf, wbuf, 2 * SECTOR_SIZE) == 0);
}

static void fd_block_hook(task_t *task, list_t *blist, int timeout_ms) {
    (void)blist; (void)timeout_ms;
    if (fd_pending_irq) { fd_pending_irq = false; fire_fd_irq(); }
    else task_unblock(task, -ETIME);
}

static void sb_block_hook(task_t *task, list_t *blist, int timeout_ms) {
    (void)blist; (void)timeout_ms;
    if (sb_fault == SB_F_TIMEOUT) task_unblock(task, -ETIME);
    else { CHECK(dma_unmasked[1] || dma_unmasked[5]); fire_sb_irq(); }
}

static void test_floppy_and_sb16_suite(void) {
    device_init();
    active_hw = HW_FLOPPY;
    block_hook = fd_block_hook;
    fd_dor_last = 0x0C;
    for (u32 i = 0; i < sizeof(fd_disk_mem); i++)
        fd_disk_mem[i] = (u8)((i * 29 + 3) & 0xFF);

    floppy_init();
    device_t *fdev = device_find(DEV_FLOPPY, 0);
    CHECK(fdev != NULL);

    static u8 fbuf[2 * SECTOR_SIZE], fwbuf[2 * SECTOR_SIZE];
    for (int i = 0; i < 2 * SECTOR_SIZE; i++) fwbuf[i] = (u8)(0xC3 ^ (i & 0xFF));

    if_enabled = true;
    fd_fault = FD_F_DELAYED_IRQ;
    CHECK(device_read(fdev->dev, fbuf, 2, 36, 0) == EOK);
    CHECK(memcmp(fbuf, &fd_disk_mem[36 * SECTOR_SIZE], 2 * SECTOR_SIZE) == 0);
    CHECK(!dma_unmasked[2] && active_timer_count == 1 && if_enabled == true);

    fd_fault = FD_F_EARLY_IRQ;
    CHECK(device_write(fdev->dev, fwbuf, 2, 36, 0) == EOK);
    CHECK(memcmp(&fd_disk_mem[36 * SECTOR_SIZE], fwbuf, 2 * SECTOR_SIZE) == 0 && !dma_unmasked[2]);

    int fd_resets = fd_reset_count;
    fd_fault = FD_F_SEEK_TIMEOUT;
    CHECK(device_read(fdev->dev, fbuf, 1, 0, 0) == -ETIME && fd_reset_count == fd_resets + 1 && !dma_unmasked[2]);
    fire_fd_irq();

    fd_resets = fd_reset_count;
    fd_fault = FD_F_XFER_TIMEOUT;
    CHECK(device_read(fdev->dev, fbuf, 1, 0, 0) == -ETIME && fd_reset_count == fd_resets + 1 && !dma_unmasked[2]);
    fire_fd_irq();

    fd_fault = FD_F_XFER_ERROR;
    CHECK(device_read(fdev->dev, fbuf, 1, 0, 0) == -EIO && !dma_unmasked[2]);

    fd_fault = FD_F_DELAYED_IRQ;
    memset(fbuf, 0, sizeof(fbuf));
    CHECK(device_read(fdev->dev, fbuf, 2, 36, 0) == EOK && memcmp(fbuf, fwbuf, 2 * SECTOR_SIZE) == 0);
    CHECK(device_read(fdev->dev, fbuf, 0, 0, 0) == -EINVAL && device_read(fdev->dev, fbuf, 1, 2880, 0) == -EINVAL);
    CHECK(device_ioctl(fdev->dev, DEV_CMD_SECTOR_START, NULL, 0) == 0);
    CHECK(device_ioctl(fdev->dev, DEV_CMD_SECTOR_SIZE, NULL, 0) == 2880);
    CHECK(device_ioctl(fdev->dev, 9999, NULL, 0) == -EINVAL);
    fire_all_sim_timers();
    CHECK(active_timer_count == 0);

    active_hw = HW_SB16;
    block_hook = sb_block_hook;
    sb16_init();
    device_t *sdev = device_find(DEV_SB16, 0);
    CHECK(sdev != NULL);

    static char pcm[512];
    for (int i = 0; i < 512; i++) pcm[i] = (char)(i & 0xFF);
    CHECK(device_ioctl(sdev->dev, SB16_CMD_ON, 0, 0) == EOK);
    CHECK(device_ioctl(sdev->dev, SB16_CMD_MONO8, 0, 0) == EOK);
    sb_fault = SB_F_DELAYED_IRQ;
    CHECK(device_write(sdev->dev, pcm, 256, 0, 0) == 256 && !dma_unmasked[1] && sb_last_cmd == 0xC0 && sb_last_len_param == 255);

    CHECK(device_ioctl(sdev->dev, SB16_CMD_STEREO16, 0, 0) == EOK);
    sb_fault = SB_F_EARLY_IRQ;
    CHECK(device_write(sdev->dev, pcm, 512, 0, 0) == 512 && !dma_unmasked[5] && sb_last_cmd == 0xB0 && sb_last_len_param == 127);
    CHECK(device_write(sdev->dev, pcm, 0, 0, 0) == 0 && device_write(sdev->dev, pcm, 2, 0, 0) == -EINVAL && device_write(sdev->dev, pcm, 0x8001, 0, 0) == -EINVAL);

    int sb_stops = sb_stop_count, sb_resets = sb_reset_count;
    sb_fault = SB_F_TIMEOUT;
    CHECK(device_write(sdev->dev, pcm, 512, 0, 0) == -ETIME && !dma_unmasked[5] && sb_stop_count == sb_stops + 1 && sb_reset_count == sb_resets + 1);
    fire_sb_irq();

    sb_fault = SB_F_DELAYED_IRQ;
    CHECK(device_write(sdev->dev, pcm, 512, 0, 0) == 512 && !dma_unmasked[5]);
    CHECK(device_ioctl(sdev->dev, 9999, NULL, 0) == -EINVAL);
    CHECK(device_ioctl(sdev->dev, SB16_CMD_OFF, 0, 0) == EOK);
}

static int blk_exec_log[16], blk_exec_cnt = 0;
static bool blk_fail_offset_30 = false;
static device_t *blk_dev_ptr = NULL;
static request_t fake_reqs[4];

static int fake_geometry(void *dev, int cmd, void *args, int flags) {
    int *bounds = dev;
    return cmd == DEV_CMD_SECTOR_START ? bounds[0] : bounds[1];
}

static int fake_blk_ioctl(void *dev, int cmd, void *args, int flags) {
    (void)dev; (void)cmd; (void)args; (void)flags;
    return -EINVAL;
}

static int fake_blk_read(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)dev; (void)buf; (void)count; (void)flags;
    blk_exec_log[blk_exec_cnt++] = (int)idx;
    if (idx == 10) {
        u32 offsets[4] = { 50, 30, 20, 5 };
        irqsave_t s = irqsave();
        for (int i = 0; i < 4; i++) {
            memset(&fake_reqs[i], 0, sizeof(request_t));
            fake_reqs[i].dev = blk_dev_ptr->dev;
            fake_reqs[i].offset = offsets[i];
            fake_reqs[i].task = &peer_tasks[i];
            peer_tasks[i].magic = XJOS_MAGIC;
            peer_tasks[i].state = TASK_BLOCKED;
            list_node_init(&peer_tasks[i].node);
            list_push(&blk_dev_ptr->wait_list, &peer_tasks[i].node);
            list_node_init(&fake_reqs[i].node);
            list_insert_sort(&blk_dev_ptr->request_list, &fake_reqs[i].node,
                             list_node_offset(request_t, node, offset));
        }
        irqrestore(s);
    }
    return (blk_fail_offset_30 && idx == 30) ? -EIO : EOK;
}

static void test_block_request_queue(void) {
    active_hw = HW_NONE;
    device_init();
    static const device_ops_t fake_blk_ops = {
        .ioctl = fake_blk_ioctl,
        .read = fake_blk_read,
    };
    dev_t d = device_install(DEV_BLOCK, DEV_RAMDISK, (void *)1, "tmd", 0,
                             &fake_blk_ops);
    int disk[] = {0, 100}, part[] = {70, 20};
    device_ops_t ops = { .ioctl = fake_geometry, .read = fake_blk_read, .write = fake_blk_read };
    dev_t parent = device_install(DEV_BLOCK, DEV_IDE_DISK, disk, "disk", 0, &ops);
    dev_t child = device_install(DEV_BLOCK, DEV_IDE_PART, part, "part", parent, &ops);
    blk_exec_cnt = 0;
    CHECK(device_read(child, NULL, 1, 19, 0) == EOK && blk_exec_log[0] == 89);
    CHECK(device_request(child, NULL, 2, 18, 0, REQ_WRITE) == EOK && blk_exec_log[1] == 88);
    CHECK(device_write(child, NULL, 2, 19, 0) == -EIO);
    CHECK(device_request(child, NULL, 1, ~0u, 0, REQ_READ) == -EIO);
    part[0] = 95;
    CHECK(device_read(child, NULL, 1, 5, 0) == -EIO);
    CHECK(blk_exec_cnt == 2 && !device_get(parent)->active_req);
    blk_dev_ptr = device_get(d);

    blk_exec_cnt = 0;
    CHECK(device_request(d, NULL, 1, 7, 0, REQ_READ) == EOK);
    CHECK(blk_exec_cnt == 1 && blk_exec_log[0] == 7 && blk_dev_ptr->active_req == NULL &&
          list_empty(&blk_dev_ptr->request_list) && list_empty(&blk_dev_ptr->wait_list));

    blk_dev_ptr->direct = DIRECT_UP;
    blk_exec_cnt = 0;
    blk_fail_offset_30 = true;
    int expected[5] = { 10, 20, 30, 50, 5 };
    CHECK(device_request(d, NULL, 1, 10, 0, REQ_READ) == EOK);
    CHECK(blk_exec_cnt == 1 && blk_exec_log[0] == 10);

    for (int step = 1; step < 5; step++) {
        request_t *active = blk_dev_ptr->active_req;
        CHECK(active != NULL && (int)active->offset == expected[step] && active->task == NULL);
        err_t r = fake_blk_read((void *)1, NULL, 1, active->offset, 0);
        CHECK(expected[step] == 30 ? (r == -EIO) : (r == EOK));

        irqsave_t s = irqsave();
        list_t *list = &blk_dev_ptr->request_list;
        if (blk_dev_ptr->direct == DIRECT_UP && active->node.next == &list->head)
            blk_dev_ptr->direct = DIRECT_DOWN;
        else if (blk_dev_ptr->direct == DIRECT_DOWN && active->node.prev == &list->head)
            blk_dev_ptr->direct = DIRECT_UP;
        list_node_t *nxt = (blk_dev_ptr->direct == DIRECT_UP) ? active->node.next : active->node.prev;
        request_t *nextreq = (nxt == &list->head) ? NULL : list_entry(nxt, request_t, node);
        list_remove(&active->node);
        if (nextreq) {
            task_t *nt = nextreq->task;
            CHECK(nt != NULL && nt->state == TASK_BLOCKED);
            nextreq->task = NULL;
            blk_dev_ptr->active_req = nextreq;
            task_unblock(nt, EOK);
        } else {
            CHECK(list_empty(&blk_dev_ptr->request_list) && list_empty(&blk_dev_ptr->wait_list));
            blk_dev_ptr->active_req = NULL;
        }
        irqrestore(s);
    }

    CHECK(blk_exec_cnt == 5);
    for (int i = 0; i < 5; i++) CHECK(blk_exec_log[i] == expected[i]);
    CHECK(blk_dev_ptr->active_req == NULL && list_empty(&blk_dev_ptr->request_list) && list_empty(&blk_dev_ptr->wait_list));
}

void _start(void) {
    void *dma_map = sys_mmap2((void *)0x90000, 0x10000, 3, 0x32, -1, 0);
    CHECK(dma_map == (void *)0x90000);
    main_task.state = TASK_RUNNING;
    main_task.magic = XJOS_MAGIC;

    test_completion_suite();
    test_ide_suite();
    test_floppy_and_sb16_suite();
    test_block_request_queue();
    finish(0);
}
