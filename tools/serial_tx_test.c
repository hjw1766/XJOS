// Host-only i386 test. Link the ordinary serial, mutex, semaphore and wait
// objects. Simulate port I/O and the task switch to control the exact time
// at which THRE or a signal arrives. Never access a physical UART.
#include <drivers/device.h>
#include <hardware/io.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/interrupt.h>
#include <xjos/task.h>

extern void serial_init(void);

enum { COM2 = 0x2f8, IER = 1, IIR = 2, LSR = 5, THRE = 0x20, THRI = 2 };
enum scenario { READY, RECHECK, IRQ, SIGNAL, PARTIAL, PENDING };
static enum scenario test;
static bool probing, enabled, ready, irq_pending;
static u8 ier;
static int sent, arms, sleeps, wakes;
static task_t writer, contender;
static task_t *current = &writer;
static void *port;
static device_ops_t ops;
static void (*irq_handler)(int);

static noreturn void finish(int status) {
    // Linux i386 exit. No host libc is needed.
    __asm__ volatile("int $0x80" : : "a"(1), "b"(status));
    __builtin_unreachable();
}

#define CHECK(expr) do { if (!(expr)) finish(__LINE__); } while (0)
void assertion_failed(char *e, char *f, char *b, int line) { finish(250); }
void debug(char *file, int line, const char *fmt, ...) {}
bool get_interrupt_state(void) { return enabled; }
irqsave_t irqsave(void) { bool old = enabled; enabled = false; return old; }
void irqrestore(irqsave_t old) { enabled = old; }
void set_interrupt_mask(u32 irq, bool on) {}
void send_eoi(int vector) { CHECK(vector == IRQ_MASTER_NR + IRQ_SERIAL_2); }

void set_interrupt_handler(u32 irq, handler_t handler) {
    if (irq == IRQ_SERIAL_2)
        irq_handler = handler;
}

dev_t device_install(int type, int subtype, void *ptr, char *name,
                     dev_t parent, device_ops_t *dev_ops) {
    if (name[3] == '2') {
        port = ptr;
        ops = *dev_ops;
    }
    return 0;
}

u8 inb(u16 addr) {
    if (probing)
        return addr == COM2 ? 0xae : 0;
    CHECK(!enabled);
    if (addr == COM2 + LSR)
        return ready ? THRE : 0;
    CHECK(addr == COM2 + IIR);
    if (!irq_pending)
        return 1;
    irq_pending = false;
    return THRI;
}

void outb(u16 addr, u8 value) {
    if (probing)
        return;
    CHECK(!enabled);
    if (addr == COM2 + IER) {
        CHECK(value == 5 || value == 7);
        ier = value;
        if (ier & THRI) {
            CHECK(++arms == 1);
            if (test == RECHECK)
                ready = true;
        }
        return;
    }
    CHECK(addr == COM2 && ready && ier == 5);
    CHECK(sent < 2 && value == "ab"[sent]);
    ++sent;
    if (test == PARTIAL)
        ready = false;
}

task_t *running_task(void) { return current; }
void task_yield(void) { finish(249); }
bool task_signal_pending(task_t *task) {
    return task == &contender || test == PENDING;
}

void task_unblock(task_t *task, int reason) {
    CHECK(!enabled && task == &writer && task->state == TASK_INTERRUPTIBLE);
    CHECK(++wakes == 1 && (reason != EOK || ier == 5));
    list_remove(&task->node);
    task->wait_result = reason;
    task->state = TASK_READY;
}

int task_block(task_t *task, list_t *list, task_state_t state, int timeout) {
    CHECK(!enabled && task == &writer && state == TASK_INTERRUPTIBLE);
    CHECK(timeout == TIMELESS && ier == 7 && ++sleeps == 1);
    list_push(list, &task->node);
    task->state = state;

    // A second writer with a pending signal cannot take the first writer's
    // lock, write a byte or turn off its interrupt.
    current = &contender;
    CHECK(ops.write(port, "!", 1, 0, 0) == -EINTR && ier == 7);
    current = &writer;
    if (test == IRQ) {
        ready = irq_pending = true;
        irq_handler(IRQ_MASTER_NR + IRQ_SERIAL_2);
    } else {
        CHECK(test == SIGNAL || test == PARTIAL);
        task_unblock(task, -EINTR);
    }
    CHECK(list_empty(list) && task->state == TASK_READY);
    task->state = TASK_RUNNING;
    return task->wait_result;
}

void _start(void) {
    probing = true;
    serial_init();
    probing = false;
    CHECK(port && ops.write && irq_handler);
    writer.state = contender.state = TASK_RUNNING;
    for (int i = 0; i < 100; ++i) {
        for (test = READY; test <= PENDING; ++test) {
            enabled = i & 1;
            ready = test == READY || test == PARTIAL;
            sent = arms = sleeps = wakes = 0;
            ier = 5;
            int expected = test == PARTIAL ? 1 : (test == SIGNAL || test == PENDING ? -EINTR : 2);
            CHECK(ops.write(port, "ab", 2, 0, 0) == expected);
            CHECK(sent == (expected < 0 ? 0 : expected));
            CHECK(arms == (test != READY) && ier == 5 && enabled == (i & 1));
            CHECK(sleeps == (test == IRQ || test == SIGNAL || test == PARTIAL));
            CHECK(wakes == sleeps && current == &writer);
            // A late THRI must not re-enqueue an interrupted task.
            irqsave_t old = irqsave();
            irq_pending = true;
            irq_handler(IRQ_MASTER_NR + IRQ_SERIAL_2);
            irqrestore(old);
            CHECK(!irq_pending && wakes == sleeps && ier == 5);
            // A different owner must be able to acquire the port immediately.
            current = &contender;
            ready = true;
            sent = 0;
            CHECK(ops.write(port, "a", 1, 0, 0) == 1 && sent == 1);
            CHECK(ier == 5 && enabled == (i & 1));
            current = &writer;
        }
    }
    finish(0);
}
