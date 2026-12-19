#include <drivers/device.h>
#include <xjos/string.h>
#include <xjos/task.h>
#include <xjos/interrupt.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/arena.h>
#include <xjos/errno.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

static device_t devices[DEVICE_NR];

// get null device
static device_t *get_null_device(void) {
    for (size_t i = 1; i < DEVICE_NR; i++) {
        device_t *device = &devices[i];
        if (device->type == DEV_NULL)
            return device;
    }

    panic("no more devices!!!");
    return NULL;
}

int device_ioctl(dev_t dev, int cmd, void *args, int flags) {
    device_t *device = device_get(dev);
    if (device->ops.ioctl) {
        return device->ops.ioctl(device->ptr, cmd, args, flags);
    }

    LOGK("ioctl of device %d not implemented!!!\n", dev);
    return EOF;
}

// A partition device maps lba 0 to its first sector; the request path adds the
// partition start, so the direct path (minix_read on a block device) must too.
static idx_t device_part_start(device_t *device) {
    if (device->type != DEV_BLOCK || !device->ops.ioctl)
        return 0;

    int start = device->ops.ioctl(device->ptr, DEV_CMD_SECTOR_START, NULL, 0);
    return start > 0 ? (idx_t)start : 0;
}

int device_read(dev_t dev, void *buf, size_t count, idx_t idx, int flags) {
    device_t *device = device_get(dev);
    if (device->ops.read) {
        return device->ops.read(device->ptr, buf, count, idx + device_part_start(device), flags);
    }

    LOGK("read of device %d not implemented!!!\n", dev);
    return EOF;
}

int device_write(dev_t dev, void *buf, size_t count, idx_t idx, int flags) {
    device_t *device = device_get(dev);
    if (device->ops.write) {
        return device->ops.write(device->ptr, buf, count, idx + device_part_start(device), flags);
    }

    LOGK("write of device %d not implemented!!!\n", dev);
    return EOF;
}

dev_t device_install(
    int type, int subtype,
    void *ptr, const char *name, dev_t parent,
    const device_ops_t *ops) {
    device_t *device = get_null_device();
    device->ptr = ptr;
    device->parent = parent;
    device->type = type;
    device->subtype = subtype;
    strlcpy(device->name, name, NAMELEN);

    if (ops)
        device->ops = *ops;
    else
        memset(&device->ops, 0, sizeof(device->ops));
    return device->dev;
}

void device_init(void) {
    for (size_t i = 0; i < DEVICE_NR; i++) {
        device_t *device = &devices[i];
        strcpy((char *)device->name, "null");

        device->type = DEV_NULL;
        device->subtype = DEV_NULL;
        device->dev = i;
        device->parent = 0;
        memset(&device->ops, 0, sizeof(device->ops));

        list_init(&device->request_list);
        list_init(&device->wait_list);
        device->active_req = NULL;
        device->direct = DIRECT_UP;
    }
}

device_t *device_find(int subtype, idx_t idx) {
    idx_t nr = 0;
    for (size_t i = 0; i < DEVICE_NR; i++) {
        device_t *device = &devices[i];
        if (device->subtype != subtype)
            continue;
        if (nr == idx)
            return device;
        nr++;
    }

    return NULL;
}

device_t *device_get(dev_t dev) {
    assert(dev < DEVICE_NR);
    device_t *device = &devices[dev];
    assert(device->type != DEV_NULL);

    return device;
}

static int do_request(request_t *req) {
    MM_TRACEK("dev %d do request pba %d\n", req->dev, req->offset);

    switch (req->type) {
        case REQ_READ:
            return device_read(req->dev, req->buf, req->count, req->offset, req->flags);
        case REQ_WRITE:
            return device_write(req->dev, req->buf, req->count, req->offset, req->flags);
        default:
            panic("req type %d unknown!!!\n", req->type);
            return -EINVAL;
    }
}

static request_t *request_nextreq(device_t *device, request_t *req) {
    list_t *list = &device->request_list;

    // change direction at the ends
    if (device->direct == DIRECT_UP && req->node.next == &list->head)
        device->direct = DIRECT_DOWN;
    else if (device->direct == DIRECT_DOWN && req->node.prev == &list->head)
        device->direct = DIRECT_UP;

    // get next req according to direction
    list_node_t *next = NULL;
    if (device->direct == DIRECT_UP)
        next = req->node.next;
    else
        next = req->node.prev;

    if (next == &list->head)
        return NULL;

    return list_entry(next, request_t, node);
}

err_t device_request(dev_t dev, void *buf, u8 count, idx_t idx, int flags, u32 type) {
    device_t *device = device_get(dev);
    assert(device->type == DEV_BLOCK);

    idx_t offset = idx + device_part_start(device);
    // get parent device, /dev/hda1 -> /dev/hda
    if (device->parent)
        device = device_get(device->parent);

    // Synchronous request lives on the caller's stack until ownership is
    // acquired, executed once, and handed off after removal from request_list.
    request_t req;
    memset(&req, 0, sizeof(req));
    req.dev = device->dev;
    req.buf = buf;
    req.count = count;
    req.idx = idx;
    req.offset = offset;
    req.flags = flags;
    req.type = type;
    req.task = NULL;
    list_node_init(&req.node);

    MM_TRACEK("dev %d request idx %d\n", req.dev, req.idx);

    irqsave_t saved = irqsave();
    list_insert_sort(&device->request_list, &req.node, list_node_offset(request_t, node, offset));

    if (device->active_req == NULL) {
        device->active_req = &req;
    } else {
        req.task = running_task();
        while (device->active_req != &req) {
            err_t wret = task_block(req.task, &device->wait_list, TASK_BLOCKED, TIMELESS);
            assert(wret == EOK);
        }
        assert(req.task == NULL);
    }
    irqrestore(saved);

    err_t ret = do_request(&req);

    // Always remove req and wake the elevator successor, even when do_request fails.
    saved = irqsave();
    assert(device->active_req == &req);
    request_t *nextreq = request_nextreq(device, &req);
    list_remove(&req.node);

    if (nextreq) {
        assert(nextreq != &req);
        task_t *next_task = nextreq->task;
        assert(next_task != NULL);
        assert(next_task->magic == XJOS_MAGIC);
        assert(next_task->state == TASK_BLOCKED);
        nextreq->task = NULL;
        device->active_req = nextreq;
        task_unblock(next_task, EOK);
    } else {
        assert(list_empty(&device->request_list));
        assert(list_empty(&device->wait_list));
        device->active_req = NULL;
    }
    irqrestore(saved);

    return ret;
}

#ifdef XJOS_KERNEL_SELFTEST
#include <xjos/wait_test.h>

int device_test_all_idle(void) {
    irqsave_t saved = irqsave();
    for (size_t i = 1; i < DEVICE_NR; i++) {
        device_t *dev = &devices[i];
        if (dev->type != DEV_BLOCK)
            continue;
        if (dev->active_req != NULL ||
            !list_empty(&dev->request_list) ||
            !list_empty(&dev->wait_list)) {
            irqrestore(saved);
            return -EBUSY;
        }
    }
    irqrestore(saved);
    return EOK;
}
#endif
