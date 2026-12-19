#ifndef XJOS_DEVICE_H
#define XJOS_DEVICE_H

#include <xjos/types.h>
#include <xjos/list.h>

#define DEVICE_NR 64
#define NAMELEN 16

// device type
enum device_type_t {
    DEV_NULL,       // empty device
    DEV_CHAR,       // character device
    DEV_BLOCK       // block device
};

// device child type
enum device_subtype_t {
    DEV_CONSOLE = 1,    // console
    DEV_KEYBOARD,       // keyboard
    DEV_SERIAL,         // serial port
    DEV_TTY,            // tty
    DEV_SB16,           // sound blaster 16
    DEV_IDE_DISK,       // IDE disk
    DEV_IDE_PART,       // IDE disk part
    DEV_RAMDISK,        // ramdisk
    DEV_FLOPPY,         // floppy disk
};

// device commands
enum device_cmd_t {
    DEV_CMD_SECTOR_START = 1,   // get dev start sector
    DEV_CMD_SECTOR_SIZE,        // get dev sector size
};

#define REQ_READ 0
#define REQ_WRITE 1

#define DIRECT_UP 0
#define DIRECT_DOWN 1

// Unified device driver operation prototypes.
// Return contract:
// - DEV_CHAR read/write: count is bytes; return bytes transferred (>= 0) or -errno (< 0).
// - DEV_BLOCK read/write: count and idx are 512B sectors; return EOK (0) or -errno (< 0).
// - ioctl: return EOK (0) or non-negative query value (e.g. sector start/count), or -errno (< 0).
// - Unsupported op (NULL) in device_ioctl/device_read/device_write returns EOF (-EEOF).
typedef int (*device_ioctl_t)(void *dev, int cmd, void *args, int flags);
typedef int (*device_read_t)(void *dev, void *buf, size_t count, idx_t idx, int flags);
typedef int (*device_write_t)(void *dev, void *buf, size_t count, idx_t idx, int flags);

typedef struct device_ops_t {
    device_ioctl_t ioctl;
    device_read_t read;
    device_write_t write;
} device_ops_t;

typedef struct request_t {
    dev_t dev;
    u32 type;
    u32 idx;
    u32 offset;
    u32 count;
    int flags;
    u8 *buf;
    struct task_t *task;        // waiting task while queued, NULL once active
    list_node_t node;           // elevator-sorted request_list node
} request_t;

typedef struct device_t {
    char name[NAMELEN];
    int type;
    int subtype;
    dev_t dev;                  // device number
    dev_t parent;               // parent device number
    void *ptr;                  // pointer to device
    list_t request_list;        // block dev elevator-sorted req list
    list_t wait_list;           // tasks blocked waiting for request handoff
    request_t *active_req;      // request currently owning execution on device
    bool direct;                // block dev direct up/down

    // driver entry points, all optional
    device_ops_t ops;
} device_t;

// initialize device table
void device_init(void);

// built-in device driver initialization entry points
void keyboard_init(void);
void serial_init(void);
void ramdisk_init(void);
void floppy_init(void);

// install
dev_t device_install(
    int type, int subtype,
    void *ptr, const char *name, dev_t parent,
    const device_ops_t *ops);

// According to subtype find the device
device_t *device_find(int subtype, idx_t idx);

// According to device number find the device
device_t *device_get(dev_t dev);

// control device
int device_ioctl(dev_t dev, int cmd, void *args, int flags);

// read device
int device_read(dev_t dev, void *buf, size_t count, idx_t idx, int flags);

// write device
int device_write(dev_t dev, void *buf, size_t count, idx_t idx, int flags);

// block dev req
err_t device_request(dev_t dev, void *buf, u8 count, idx_t idx, int flags, u32 type);

#endif /* XJOS_DEVICE_H */
