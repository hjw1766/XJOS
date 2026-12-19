#include <hardware/io.h>
#include <xjos/interrupt.h>
#include <xjos/fifo.h>
#include <xjos/task.h>
#include <xjos/mutex.h>
#include <xjos/assert.h>
#include <drivers/device.h>
#include <xjos/debug.h>
#include <xjos/stdarg.h>
#include <xjos/stdio.h>
#include <xjos/errno.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#define COM1_IOBASE 0x3F8 // Serial port 1 base address
#define COM2_IOBASE 0x2F8 // Serial port 2 base address

// 16550 UART register offsets
#define COM_DATA          0 // RBR (read) / THR (write) / DLL (DLAB=1)
#define COM_INTR_ENABLE   1 // IER / DLM (DLAB=1)
#define COM_BAUD_LSB      0
#define COM_BAUD_MSB      1
#define COM_INTR_IDENTIFY 2 // IIR (read)
#define COM_FIFO_CTRL     2 // FCR (write)
#define COM_LINE_CONTROL  3 // LCR
#define COM_MODEM_CONTROL 4 // MCR
#define COM_LINE_STATUS   5 // LSR
#define COM_MODEM_STATUS  6 // MSR

// Interrupt Enable Register (IER) bits
#define IER_RDI  0x01 // Received Data Available
#define IER_THRI 0x02 // Transmitter Holding Register Empty
#define IER_RLSI 0x04 // Receiver Line Status
#define IER_MSI  0x08 // Modem Status

// Interrupt Identification Register (IIR) masks and causes
#define IIR_NO_INT  0x01 // 1 = no interrupt pending
#define IIR_ID_MASK 0x0E // bits 3:1 identify highest-priority cause
#define IIR_MSI     0x00 // Modem Status
#define IIR_THRI    0x02 // Transmitter Holding Register Empty
#define IIR_RDI     0x04 // Received Data Available
#define IIR_RLSI    0x06 // Receiver Line Status
#define IIR_CTI     0x0C // Character Timeout Indication (FIFO)

// FIFO Control Register (FCR) bits
#define FCR_ENABLE   0x01 // Enable 16550 FIFOs (1-byte RX trigger when bits 7:6 = 00)
#define FCR_CLEAR_RX 0x02 // Clear RX FIFO
#define FCR_CLEAR_TX 0x04 // Clear TX FIFO

// Modem Control Register (MCR) bits
#define MCR_DTR  0x01
#define MCR_RTS  0x02
#define MCR_OUT1 0x04
#define MCR_OUT2 0x08 // Enables UART IRQ line to the PIC
#define MCR_LOOP 0x10 // Local loopback diagnostic mode

// Line Status Register (LSR) bits
#define LSR_DR   0x01
#define LSR_OE   0x02
#define LSR_PE   0x04
#define LSR_FE   0x08
#define LSR_BI   0x10
#define LSR_THRE 0x20
#define LSR_TEMT 0x40
#define LSR_IE   0x80

#define BUF_LEN    256
#define SERIAL_NR  2

typedef struct serial_t {
    u16 iobase;                 // I/O port base address
    u32 irq;                    // Hardware IRQ number
    u8 ier;                     // Software shadow of IER
    bool present;               // True only after loopback probe succeeds
    fifo_t rx_fifo;             // Receive ring buffer
    char rx_buf[BUF_LEN];       // Receive buffer storage
    mutex_t rlock;              // Serializes concurrent readers
    task_t *rx_waiter;          // Task blocked waiting for RX data
    mutex_t wlock;              // Serializes concurrent writers
    task_t *tx_waiter;          // Task blocked waiting for TX holding reg empty
} serial_t;

static const struct {
    u16 iobase;
    u32 irq;
    const char *name;
} serial_ports[SERIAL_NR] = {
    {COM1_IOBASE, IRQ_SERIAL_1, "com1"},
    {COM2_IOBASE, IRQ_SERIAL_2, "com2"},
};

static serial_t serials[SERIAL_NR]; // [0]=COM1 (IRQ4), [1]=COM2 (IRQ3)


static serial_t *serial_from_irq(u32 irq) {
    if (irq == IRQ_SERIAL_1)
        return &serials[0];
    if (irq == IRQ_SERIAL_2)
        return &serials[1];
    return NULL;
}

static void serial_enable_thri(serial_t *serial) {
    assert(!get_interrupt_state());
    if (!(serial->ier & IER_THRI)) {
        serial->ier |= IER_THRI;
        outb(serial->iobase + COM_INTR_ENABLE, serial->ier);
    }
}

static void serial_disable_thri(serial_t *serial) {
    assert(!get_interrupt_state());
    if (serial->ier & IER_THRI) {
        serial->ier &= (u8)~IER_THRI;
        outb(serial->iobase + COM_INTR_ENABLE, serial->ier);
    }
}

// Called from serial_handler with IF=0.
static void serial_recv_data(serial_t *serial) {
    assert(!get_interrupt_state());

    bool received = false;
    while (inb(serial->iobase + COM_LINE_STATUS) & LSR_DR) {
        char ch = (char)inb(serial->iobase + COM_DATA);
        if (ch == '\r')
            ch = '\n';
        fifo_put(&serial->rx_fifo, ch);
        received = true;
    }

    if (received && serial->rx_waiter != NULL) {
        task_t *waiter = serial->rx_waiter;
        serial->rx_waiter = NULL;
        task_unblock(waiter, EOK);
    }
}

static void serial_handler(int vector) {
    u32 irq = (u32)(vector - IRQ_MASTER_NR);
    assert(irq == IRQ_SERIAL_1 || irq == IRQ_SERIAL_2);
    send_eoi(vector);

    serial_t *serial = serial_from_irq(irq);
    if (!serial || !serial->present)
        return;

    // Acknowledge and drain all pending UART interrupt causes.
    for (int guard = 0; guard < 16; guard++) {
        u8 iir = inb(serial->iobase + COM_INTR_IDENTIFY);
        if (iir & IIR_NO_INT)
            break;

        switch (iir & IIR_ID_MASK) {
            case IIR_RLSI:
                // Reading LSR clears line status error interrupts.
                (void)inb(serial->iobase + COM_LINE_STATUS);
                break;
            case IIR_RDI:
            case IIR_CTI:
                serial_recv_data(serial);
                break;
            case IIR_THRI:
                // Mask THRE immediately so idle UART never re-triggers continuously.
                serial_disable_thri(serial);
                if (serial->tx_waiter != NULL) {
                    task_t *waiter = serial->tx_waiter;
                    serial->tx_waiter = NULL;
                    task_unblock(waiter, EOK);
                }
                break;
            case IIR_MSI:
                // Reading MSR clears modem status interrupts.
                (void)inb(serial->iobase + COM_MODEM_STATUS);
                break;
            default:
                break;
        }
    }

    // Drain any byte that arrived concurrently with IIR acknowledgement.
    if (inb(serial->iobase + COM_LINE_STATUS) & LSR_DR) {
        serial_recv_data(serial);
    }
}

int serial_read(serial_t *serial, char *buf, u32 count) {
    if (!serial || !serial->present)
        return -ENODEV;
    if (count == 0)
        return 0;

    mutex_lock(&serial->rlock);

    int nr = 0;
    while (nr < (int)count) {
        irqsave_t intr = irqsave();

        while (fifo_empty(&serial->rx_fifo)) {
            if (nr > 0) {
                irqrestore(intr);
                mutex_unlock(&serial->rlock);
                return nr;
            }

            assert(serial->rx_waiter == NULL);
            task_t *current = running_task();
            serial->rx_waiter = current;
            err_t ret = task_block(current, NULL, TASK_BLOCKED, TIMELESS);
            if (serial->rx_waiter == current)
                serial->rx_waiter = NULL;

            if (ret < EOK || (current->signal & ~current->blocked)) {
                irqrestore(intr);
                mutex_unlock(&serial->rlock);
                return ret < EOK ? ret : -EINTR;
            }
        }

        while (nr < (int)count && !fifo_empty(&serial->rx_fifo)) {
            buf[nr++] = fifo_get(&serial->rx_fifo);
        }

        irqrestore(intr);

        if (nr > 0)
            break;
    }

    mutex_unlock(&serial->rlock);
    return nr;
}

int serial_write(serial_t *serial, char *buf, u32 count) {
    if (!serial || !serial->present)
        return -ENODEV;
    if (count == 0)
        return 0;

    mutex_lock(&serial->wlock);

    int nr = 0;
    while (nr < (int)count) {
        irqsave_t intr = irqsave();

        if (inb(serial->iobase + COM_LINE_STATUS) & LSR_THRE) {
            outb(serial->iobase + COM_DATA, buf[nr++]);
            irqrestore(intr);
            continue;
        }

        assert(serial->tx_waiter == NULL);
        task_t *current = running_task();
        serial->tx_waiter = current;
        serial_enable_thri(serial);

        err_t ret = EOK;
        // Re-check LSR_THRE after arming IER_THRI so we cannot miss the edge.
        if (!(inb(serial->iobase + COM_LINE_STATUS) & LSR_THRE)) {
            ret = task_block(current, NULL, TASK_BLOCKED, TIMELESS);
        }

        if (serial->tx_waiter == current)
            serial->tx_waiter = NULL;
        serial_disable_thri(serial);

        if (ret < EOK || (current->signal & ~current->blocked)) {
            irqrestore(intr);
            mutex_unlock(&serial->wlock);
            return nr > 0 ? nr : (ret < EOK ? ret : -EINTR);
        }

        irqrestore(intr);
    }

    mutex_unlock(&serial->wlock);
    return nr;
}

static int serial_dev_read(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)idx;
    (void)flags;
    return serial_read((serial_t *)dev, (char *)buf, (u32)count);
}

static int serial_dev_write(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)idx;
    (void)flags;
    return serial_write((serial_t *)dev, (char *)buf, (u32)count);
}

void serial_init() {
    for (size_t i = 0; i < SERIAL_NR; i++) {
        serial_t *serial = &serials[i];
        serial->iobase = serial_ports[i].iobase;
        serial->irq = serial_ports[i].irq;
        serial->ier = 0;
        serial->present = false;
        fifo_init(&serial->rx_fifo, serial->rx_buf, BUF_LEN);
        serial->rx_waiter = NULL;
        mutex_init(&serial->rlock);
        serial->tx_waiter = NULL;
        mutex_init(&serial->wlock);

        // Disable all UART interrupts before probing/configuring.
        outb(serial->iobase + COM_INTR_ENABLE, 0x00);

        // Enable DLAB and configure baud rate 2400 bps (115200 / 0x30).
        outb(serial->iobase + COM_LINE_CONTROL, 0x80);
        outb(serial->iobase + COM_BAUD_LSB, 0x30);
        outb(serial->iobase + COM_BAUD_MSB, 0x00);

        // 8 data bits, no parity, 1 stop bit (clears DLAB).
        outb(serial->iobase + COM_LINE_CONTROL, 0x03);

        // Enable & clear 16550 FIFOs with 1-byte RX trigger level.
        outb(serial->iobase + COM_FIFO_CTRL, FCR_ENABLE | FCR_CLEAR_RX | FCR_CLEAR_TX);

        // Local loopback probe to verify the UART exists.
        outb(serial->iobase + COM_MODEM_CONTROL, MCR_LOOP | MCR_OUT2 | MCR_OUT1 | MCR_RTS | MCR_DTR);
        outb(serial->iobase + COM_DATA, 0xAE);

        if (inb(serial->iobase + COM_DATA) != 0xAE) {
            outb(serial->iobase + COM_MODEM_CONTROL, 0x00);
            LOGK("Serial COM%d not present\n", (int)(i + 1));
            continue;
        }

        // Normal operating mode: disable loopback, enable OUT2 (IRQ gate), RTS, DTR.
        outb(serial->iobase + COM_MODEM_CONTROL, MCR_OUT2 | MCR_RTS | MCR_DTR);

        // Flush any stale bytes/status left by the loopback probe.
        outb(serial->iobase + COM_FIFO_CTRL, FCR_ENABLE | FCR_CLEAR_RX | FCR_CLEAR_TX);
        (void)inb(serial->iobase + COM_LINE_STATUS);
        while (inb(serial->iobase + COM_LINE_STATUS) & LSR_DR)
            (void)inb(serial->iobase + COM_DATA);
        (void)inb(serial->iobase + COM_INTR_IDENTIFY);
        (void)inb(serial->iobase + COM_MODEM_STATUS);

        serial->present = true;
        // Enable RX data + line status interrupts; THRE is enabled on demand in serial_write.
        serial->ier = IER_RDI | IER_RLSI;

        set_interrupt_handler(serial->irq, serial_handler);
        set_interrupt_mask(serial->irq, true);
        outb(serial->iobase + COM_INTR_ENABLE, serial->ier);

        device_install(
            DEV_CHAR,
            DEV_SERIAL,
            serial,
            (char *)serial_ports[i].name,
            0,
            &(device_ops_t){NULL, serial_dev_read, serial_dev_write}
        );

        LOGK("Serial %s (0x%x, irq %d) init...\n",
             serial_ports[i].name, serial->iobase, serial->irq);
    }
}
