#include <xjos/tty.h>
#include <drivers/device.h>
#include <xjos/assert.h>
#include <xjos/fifo.h>
#include <xjos/task.h>
#include <xjos/mutex.h>
#include <xjos/debug.h>
#include <xjos/errno.h>


#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

extern task_t *tasks_table[TASK_NR];
extern int sys_kill(pid_t pid, int sig);

static tty_t typewriter;

// 向前台进程组发送 SIGINT 信号
static int tty_intr(void) {
    tty_t *tty = &typewriter;
    if (!tty->pgid)
        return 0;

    for (size_t i = 0; i < TASK_NR; i++) {
        task_t *task = tasks_table[i];
        if (!task) continue;
        if (task->pgid != tty->pgid) continue;

        sys_kill(task->pid, SIGINT);
    }

    return 0;
}

int tty_rx_notify(char *ch, bool ctrl, bool shift, bool alt) {
    switch (*ch) {
        case '\r':
            *ch = '\n';
            break;
        default:
            break;
    }

    if (!ctrl)
        return 0;

    tty_t *tty = &typewriter;
    switch (*ch) {
        case 'c':
        case 'C':
            LOGK("CTRL + C Pressed, sending SIGINT to process group %d\n", tty->pgid);
            tty_intr();
            return 1; // Consumed by the TTY. Never enqueue a synthetic NUL.
        case 'l':
        case 'L':
            device_write(tty->wdev, "\x1b[2J\x1b[0;0H\r", 12, 0, 0);
            *ch = '\r';
            return 0;
        default:
            return 1;
    }
}

static int tty_read(tty_t *tty, char *buf, u32 count) {
    return device_read(tty->rdev, buf, count, 0, 0);
}

static int tty_write(tty_t *tty, char *buf, u32 count) {
    return device_write(tty->wdev, buf, count, 0, 0);
}

static int tty_ioctl(tty_t *tty, int cmd, void *args, int flags) {
    (void)flags;
    switch (cmd) {
        case TIOCSPGRP:
            tty->pgid = (pid_t)args;
            return EOK;
        default:
            break;
    }

    return -EINVAL;
}

static int tty_dev_ioctl(void *dev, int cmd, void *args, int flags) {
    return tty_ioctl((tty_t *)dev, cmd, args, flags);
}

static int tty_dev_read(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)idx;
    (void)flags;
    return tty_read((tty_t *)dev, (char *)buf, (u32)count);
}

static int tty_dev_write(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)idx;
    (void)flags;
    return tty_write((tty_t *)dev, (char *)buf, (u32)count);
}

static const device_ops_t tty_ops = {
    .ioctl = tty_dev_ioctl,
    .read = tty_dev_read,
    .write = tty_dev_write,
};

int sys_stty(void) {
    return -ENOSYS;
}

int sys_gtty(void) {
    return -ENOSYS;
}

void tty_init(void) {
    device_t *device = NULL;

    tty_t *tty = &typewriter;

    device = device_find(DEV_KEYBOARD, 0);
    tty->rdev = device->dev;

    device = device_find(DEV_CONSOLE, 0);
    tty->wdev = device->dev;

    device_install(DEV_CHAR, DEV_TTY, tty, "tty", 0, &tty_ops);
}