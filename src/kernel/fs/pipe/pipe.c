#include <fs/fs.h>
#include <xjos/memory.h>
#include <xjos/arena.h>
#include <xjos/fifo.h>
#include <xjos/interrupt.h>
#include <xjos/wait.h>
#include <xjos/wait_test.h>
#include <xjos/assert.h>

// An anonymous pipe owns one read file and one write file. Their descriptors
// may be shared; each file holds one inode reference until its last close.
typedef struct {
    fifo_t fifo;
    wait_queue_t readers;
    wait_queue_t writers;
    bool read_open;
    bool write_open;
} pipe_t;

static err_t pipe_open(inode_t **result) {
    inode_t *inode = try_get_free_inode();
    if (!inode)
        return -ENFILE;

    pipe_t *pipe = try_kmalloc(sizeof(*pipe));
    if (!pipe)
        return -ENOMEM;
    char *storage = (char *)try_alloc_kpage(1);
    if (!storage) {
        kfree(pipe);
        return -ENOMEM;
    }

    fifo_init(&pipe->fifo, storage, PAGE_SIZE);
    wait_queue_init(&pipe->readers);
    wait_queue_init(&pipe->writers);
    pipe->read_open = pipe->write_open = false;

    *inode = (inode_t){
        .dev = -FS_TYPE_PIPE,
        .type = FS_TYPE_PIPE,
        .desc = pipe,
        .op = fs_get_op(FS_TYPE_PIPE),
        .count = 1,  // construction reference, transferred to the read file
    };
    mutex_init(&inode->lock);
    *result = inode;
    return EOK;
}

void pipe_close_end(inode_t *inode, int flags) {
    pipe_t *pipe = inode->desc;
    irqsave_t saved = irqsave();
    if ((flags & O_ACCMODE) == O_WRONLY) {
        assert(pipe->write_open);
        pipe->write_open = false;
        // Readers drain any buffered bytes before observing EOF.
        wait_queue_wake_all(&pipe->readers, EOK);
    } else {
        assert(pipe->read_open);
        pipe->read_open = false;
        wait_queue_wake_all(&pipe->writers, -EPIPE);
    }
    irqrestore(saved);
}

static void pipe_close(inode_t *inode) {
    assert(inode->count);
    if (--inode->count)
        return;

    // A sleeping read/write owns a descriptor. Both queues must already be
    // empty when the last open file (or a failed constructor) drops the inode.
    pipe_t *pipe = inode->desc;
    assert(!pipe->read_open && !pipe->write_open);
    assert(wait_queue_empty(&pipe->readers));
    assert(wait_queue_empty(&pipe->writers));
    free_kpage((u32)pipe->fifo.buf, 1);
    kfree(pipe);
    inode->desc = NULL;
    put_free_inode(inode);
}

static int pipe_read(inode_t *inode, char *data, int count, off_t offset) {
    (void)offset;
    if (!count)
        return 0;

    pipe_t *pipe = inode->desc;
    fifo_t *fifo = &pipe->fifo;
    irqsave_t saved = irqsave();
    while (fifo_empty(fifo)) {
        if (!pipe->write_open) {
            irqrestore(saved);
            return 0;
        }
        err_t err = wait_queue_sleep_locked(&pipe->readers, WAIT_INTERRUPTIBLE, TIMELESS);
        if (err < EOK) {
            irqrestore(saved);
            return err;
        }
    }

    // A short read returns immediately, even when the writer stays open.
    int nr = 0;
    while (nr < count && !fifo_empty(fifo))
        data[nr++] = fifo_get(fifo);

    wait_queue_wake_one(&pipe->writers, EOK);
    if (!fifo_empty(fifo))
        wait_queue_wake_one(&pipe->readers, EOK);
    irqrestore(saved);
    return nr;
}

static int pipe_write(inode_t *inode, char *data, int count, off_t offset) {
    (void)offset;
    if (!count)
        return 0;

    pipe_t *pipe = inode->desc;
    fifo_t *fifo = &pipe->fifo;
    int nr = 0;
    irqsave_t saved = irqsave();
    while (nr < count) {
        if (!pipe->read_open) {
            irqrestore(saved);
            return nr ? nr : -EPIPE;
        }
        if (fifo_full(fifo)) {
            err_t err = wait_queue_sleep_locked(&pipe->writers, WAIT_INTERRUPTIBLE, TIMELESS);
            if (err < EOK) {
                irqrestore(saved);
                return nr ? nr : err;
            }
            continue;
        }

        // fifo_put discards the oldest byte on overflow. Never call it full.
        while (nr < count && !fifo_full(fifo))
            fifo_put(fifo, data[nr++]);

        wait_queue_wake_one(&pipe->readers, EOK);
    }
    // Hand off unused room to another waiting writer.
    if (!fifo_full(fifo))
        wait_queue_wake_one(&pipe->writers, EOK);
    irqrestore(saved);
    return nr;
}

int sys_pipe(fd_t pipefd[2]) {
    if (!memory_access(pipefd, 2 * sizeof(fd_t), true, true))
        return -EFAULT;

    inode_t *inode;
    err_t err = pipe_open(&inode);
    if (err < EOK)
        return err;

    pipe_t *pipe = inode->desc;
    file_t *file;
    fd_t rd = fd_get(&file);
    if (rd < 0) {
        iput(inode);
        return rd;
    }
    file->inode = inode;
    file->flags = O_RDONLY;
    file->offset = 0;
    pipe->read_open = true;

    fd_t wr = fd_get(&file);
    if (wr < 0) {
        fd_put(rd);
        return wr;
    }
    inode->count++;
    file->inode = inode;
    file->flags = O_WRONLY;
    file->offset = 0;
    pipe->write_open = true;

    // Publish both descriptors only once all allocations have succeeded.
    pipefd[0] = rd;
    pipefd[1] = wr;
    return EOK;
}

#ifdef XJOS_KERNEL_SELFTEST
// The harness uses the parent's descriptor to prove its peers are asleep.
int pipe_test_peers(fd_t fd) {
    file_t *file;
    if (fd_check(fd, &file) < EOK || file->inode->type != FS_TYPE_PIPE)
        return -EBADF;
    pipe_t *pipe = file->inode->desc;
    wait_queue_t *peers = (file->flags & O_WRONLY) ? &pipe->readers : &pipe->writers;
    assert(!get_interrupt_state());
    return list_len(&peers->tasks);
}
#endif

static fs_op_t pipe_op = {
    .mkfs = fs_default_nosys,
    .super = fs_default_nosys,
    .open = fs_default_nosys,
    .close = pipe_close,
    .read = pipe_read,
    .write = pipe_write,
    .truncate = fs_default_nosys,
    .stat = fs_default_nosys,
    .permission = fs_default_nosys,
    .namei = fs_default_nosys,
    .mkdir = fs_default_nosys,
    .rmdir = fs_default_nosys,
    .link = fs_default_nosys,
    .unlink = fs_default_nosys,
    .mknod = fs_default_nosys,
    .readdir = fs_default_nosys,
};

void pipe_init(void) {
    fs_register_op(FS_TYPE_PIPE, &pipe_op);
}
