#include <xjos/interrupt.h>
#include <hardware/io.h>
#include <xjos/assert.h>
#include <xjos/debug.h>
#include <xjos/spinlock.h>
#include <xjos/task.h>
#include <xjos/fifo.h>
#include <drivers/device.h>
#include <xjos/errno.h>

#define LOGK(fmt, args...) DEBUGK(fmt, ##args)

#define KEYBOARD_DATA_PORT 0x60
#define KEYBOARD_CTRL_PORT 0x64

#define INV 0      // invisible char

#define CODE_PRINT_SCREEN_DOWN 0xB7

#define KEYBOARD_CMD_LED 0xED // set LED status
#define KEYBOARD_CMD_ACK 0xFA // ACK

static spinlock_t lock;
static task_t *waiter;  // wait task

#define BUFFER_SIZE 64
static char buffer[BUFFER_SIZE];
static fifo_t fifo;


typedef enum {
    KEY_NONE = 0,
    KEY_ESC,
    KEY_1,
    KEY_2,
    KEY_3,
    KEY_4,
    KEY_5,
    KEY_6,
    KEY_7,
    KEY_8,
    KEY_9,
    KEY_0,
    KEY_MINUS,
    KEY_EQUAL,
    KEY_BACKSPACE,
    KEY_TAB,
    KEY_Q,
    KEY_W,
    KEY_E,
    KEY_R,
    KEY_T,
    KEY_Y,
    KEY_U,
    KEY_I,
    KEY_O,
    KEY_P,
    KEY_BRACKET_L,
    KEY_BRACKET_R,
    KEY_ENTER,
    KEY_CTRL_L,
    KEY_A,
    KEY_S,
    KEY_D,
    KEY_F,
    KEY_G,
    KEY_H,
    KEY_J,
    KEY_K,
    KEY_L,
    KEY_SEMICOLON,
    KEY_QUOTE,
    KEY_BACKQUOTE,
    KEY_SHIFT_L,
    KEY_BACKSLASH,
    KEY_Z,
    KEY_X,
    KEY_C,
    KEY_V,
    KEY_B,
    KEY_N,
    KEY_M,
    KEY_COMMA,
    KEY_POINT,
    KEY_SLASH,
    KEY_SHIFT_R,
    KEY_STAR,
    KEY_ALT_L,
    KEY_SPACE,
    KEY_CAPSLOCK,
    KEY_F1,
    KEY_F2,
    KEY_F3,
    KEY_F4,
    KEY_F5,
    KEY_F6,
    KEY_F7,
    KEY_F8,
    KEY_F9,
    KEY_F10,
    KEY_NUMLOCK,
    KEY_SCRLOCK,
    KEY_PAD_7,
    KEY_PAD_8,
    KEY_PAD_9,
    KEY_PAD_MINUS,
    KEY_PAD_4,
    KEY_PAD_5,
    KEY_PAD_6,
    KEY_PAD_PLUS,
    KEY_PAD_1,
    KEY_PAD_2,
    KEY_PAD_3,
    KEY_PAD_0,
    KEY_PAD_POINT,
    KEY_54,
    KEY_55,
    KEY_56,
    KEY_F11,
    KEY_F12,
    KEY_59,
    KEY_WIN_L,
    KEY_WIN_R,
    KEY_CLIPBOARD,
    KEY_5D,
    KEY_5E,

    // Customize key
    KEY_PRINT_SCREEN,
}KEY;

static char keymap[][4] = {
    /* 扫描码 未与 shift 组合  与 shift 组合 以及相关状态 */
    /* ---------------------------------- */
    /* 0x00 */ {INV, INV, false, false},   // NULL
    /* 0x01 */ {0x1b, 0x1b, false, false}, // ESC
    /* 0x02 */ {'1', '!', false, false},
    /* 0x03 */ {'2', '@', false, false},
    /* 0x04 */ {'3', '#', false, false},
    /* 0x05 */ {'4', '$', false, false},
    /* 0x06 */ {'5', '%', false, false},
    /* 0x07 */ {'6', '^', false, false},
    /* 0x08 */ {'7', '&', false, false},
    /* 0x09 */ {'8', '*', false, false},
    /* 0x0A */ {'9', '(', false, false},
    /* 0x0B */ {'0', ')', false, false},
    /* 0x0C */ {'-', '_', false, false},
    /* 0x0D */ {'=', '+', false, false},
    /* 0x0E */ {'\b', '\b', false, false}, // BACKSPACE
    /* 0x0F */ {'\t', '\t', false, false}, // TAB
    /* 0x10 */ {'q', 'Q', false, false},
    /* 0x11 */ {'w', 'W', false, false},
    /* 0x12 */ {'e', 'E', false, false},
    /* 0x13 */ {'r', 'R', false, false},
    /* 0x14 */ {'t', 'T', false, false},
    /* 0x15 */ {'y', 'Y', false, false},
    /* 0x16 */ {'u', 'U', false, false},
    /* 0x17 */ {'i', 'I', false, false},
    /* 0x18 */ {'o', 'O', false, false},
    /* 0x19 */ {'p', 'P', false, false},
    /* 0x1A */ {'[', '{', false, false},
    /* 0x1B */ {']', '}', false, false},
    /* 0x1C */ {'\n', '\n', false, false}, // ENTER
    /* 0x1D */ {INV, INV, false, false},   // CTRL_L
    /* 0x1E */ {'a', 'A', false, false},
    /* 0x1F */ {'s', 'S', false, false},
    /* 0x20 */ {'d', 'D', false, false},
    /* 0x21 */ {'f', 'F', false, false},
    /* 0x22 */ {'g', 'G', false, false},
    /* 0x23 */ {'h', 'H', false, false},
    /* 0x24 */ {'j', 'J', false, false},
    /* 0x25 */ {'k', 'K', false, false},
    /* 0x26 */ {'l', 'L', false, false},
    /* 0x27 */ {';', ':', false, false},
    /* 0x28 */ {'\'', '"', false, false},
    /* 0x29 */ {'`', '~', false, false},
    /* 0x2A */ {INV, INV, false, false}, // SHIFT_L
    /* 0x2B */ {'\\', '|', false, false},
    /* 0x2C */ {'z', 'Z', false, false},
    /* 0x2D */ {'x', 'X', false, false},
    /* 0x2E */ {'c', 'C', false, false},
    /* 0x2F */ {'v', 'V', false, false},
    /* 0x30 */ {'b', 'B', false, false},
    /* 0x31 */ {'n', 'N', false, false},
    /* 0x32 */ {'m', 'M', false, false},
    /* 0x33 */ {',', '<', false, false},
    /* 0x34 */ {'.', '>', false, false},
    /* 0x35 */ {'/', '?', false, false},
    /* 0x36 */ {INV, INV, false, false},  // SHIFT_R
    /* 0x37 */ {'*', '*', false, false},  // PAD *
    /* 0x38 */ {INV, INV, false, false},  // ALT_L
    /* 0x39 */ {' ', ' ', false, false},  // SPACE
    /* 0x3A */ {INV, INV, false, false},  // CAPSLOCK
    /* 0x3B */ {INV, INV, false, false},  // F1
    /* 0x3C */ {INV, INV, false, false},  // F2
    /* 0x3D */ {INV, INV, false, false},  // F3
    /* 0x3E */ {INV, INV, false, false},  // F4
    /* 0x3F */ {INV, INV, false, false},  // F5
    /* 0x40 */ {INV, INV, false, false},  // F6
    /* 0x41 */ {INV, INV, false, false},  // F7
    /* 0x42 */ {INV, INV, false, false},  // F8
    /* 0x43 */ {INV, INV, false, false},  // F9
    /* 0x44 */ {INV, INV, false, false},  // F10
    /* 0x45 */ {INV, INV, false, false},  // NUMLOCK
    /* 0x46 */ {INV, INV, false, false},  // SCRLOCK
    /* 0x47 */ {'7', INV, false, false},  // pad 7 - Home
    /* 0x48 */ {'8', INV, false, false},  // pad 8 - Up
    /* 0x49 */ {'9', INV, false, false},  // pad 9 - PageUp
    /* 0x4A */ {'-', '-', false, false},  // pad -
    /* 0x4B */ {'4', INV, false, false},  // pad 4 - Left
    /* 0x4C */ {'5', INV, false, false},  // pad 5
    /* 0x4D */ {'6', INV, false, false},  // pad 6 - Right
    /* 0x4E */ {'+', '+', false, false},  // pad +
    /* 0x4F */ {'1', INV, false, false},  // pad 1 - End
    /* 0x50 */ {'2', INV, false, false},  // pad 2 - Down
    /* 0x51 */ {'3', INV, false, false},  // pad 3 - PageDown
    /* 0x52 */ {'0', INV, false, false},  // pad 0 - Insert
    /* 0x53 */ {'.', 0x7F, false, false}, // pad . - Delete
    /* 0x54 */ {INV, INV, false, false},  //
    /* 0x55 */ {INV, INV, false, false},  //
    /* 0x56 */ {INV, INV, false, false},  //
    /* 0x57 */ {INV, INV, false, false},  // F11
    /* 0x58 */ {INV, INV, false, false},  // F12
    /* 0x59 */ {INV, INV, false, false},  //
    /* 0x5A */ {INV, INV, false, false},  //
    /* 0x5B */ {INV, INV, false, false},  // Left Windows
    /* 0x5C */ {INV, INV, false, false},  // Right Windows
    /* 0x5D */ {INV, INV, false, false},  // Clipboard
    /* 0x5E */ {INV, INV, false, false},  //

    // Print Screen 是强制定义 本身是 0xB7
    /* 0x5F */ {INV, INV, false, false}, // PrintScreen
};

static bool capslock_state;
static bool scrlook_state;  // scroll lock
static bool numlock_state;
static bool extcode_state;  // extended code

#define ctrl_state (keymap[KEY_CTRL_L][2] || keymap[KEY_CTRL_L][3])

#define alt_state (keymap[KEY_ALT_L][2] || keymap[KEY_ALT_L][3])

#define shift_state (keymap[KEY_SHIFT_L][2] || keymap[KEY_SHIFT_R][2])


static void keyboard_wait() {
    u8 state;
    do {
        state = inb(KEYBOARD_CTRL_PORT);
    } while (state & 0x02); // read until keyboard data is empty
}


static void keyboard_ack() {
    u8 state;
    do {
        state = inb(KEYBOARD_DATA_PORT);
    } while (state != KEYBOARD_CMD_ACK);
}


static void set_leds() {
    u8 leds = (capslock_state << 2) | (numlock_state << 1) | (scrlook_state << 0);
    keyboard_wait();

    outb(KEYBOARD_DATA_PORT, KEYBOARD_CMD_LED);
    keyboard_ack();
    keyboard_wait();

    outb(KEYBOARD_DATA_PORT, leds);
    keyboard_ack();
}

extern int tty_rx_notify(char *ch, bool ctrl, bool shift, bool alt);

void keyboard_handler(int vector) {
    assert(vector == 0x21);
    send_eoi(vector);

    u16 scancode = inb(KEYBOARD_DATA_PORT);
    u8 ext = 2;     // normal scancode, no shift

    if (scancode == 0xe0) {
        extcode_state = true;
        return;
    }

    if (extcode_state) {
        ext = 3;

        scancode |= 0xe000;
        extcode_state = false;
    }

    // down or up, get the makecode
    u16 makecode = (scancode & 0x7f);
    if (makecode == CODE_PRINT_SCREEN_DOWN) {
        makecode = KEY_PRINT_SCREEN;
    }

    if (makecode > KEY_PRINT_SCREEN)
        return;

    // up code
    bool breakcode = ((scancode & 0x80) != 0);
    if (breakcode) {
        keymap[makecode][ext] = false;
        return;
    }

    // down code
    keymap[makecode][ext] = true;

    bool led = false;
    if (makecode == KEY_NUMLOCK) {
        numlock_state = !numlock_state;
        led = true;
    } else if (makecode == KEY_CAPSLOCK) {
        capslock_state = !capslock_state;
        led = true;
    } else if (makecode == KEY_SCRLOCK) {
        scrlook_state = !scrlook_state;
        led = true;
    }

    if (led)
        set_leds();

    // check shift
    bool shift = shift_state;

    if (capslock_state && (keymap[makecode][0] >= 'a' && keymap[makecode][0] <= 'z')) {
        shift = !shift;
    }

    char ch = 0;
    if (ext == 3 && (makecode != KEY_SLASH)) {
        ch = keymap[makecode][1];
    } else {
        ch = keymap[makecode][shift];
    }

    if (ch == INV)
        return;

    // 通知 TTY 任务有新输入了，如果 TTY 处理了这个输入（比如 Ctrl+C），就不会把它放到 FIFO 里了
    if (tty_rx_notify(&ch, ctrl_state, shift_state, alt_state) > 0)
        return;

    fifo_put(&fifo, ch);
    if (waiter != NULL) {
        task_unblock(waiter, EOK);
        waiter = NULL;
    }
}


u32 keyboard_read(void *dev, char *buffer, u32 count) {
    int nr = 0;
    while (nr < count) {
        bool intr = interrupt_disable();

        while (fifo_empty(&fifo)) {
            waiter = running_task();
            task_block(waiter, NULL, TASK_BLOCKED, TIMELESS);

            task_t *current = running_task();
            // check signal
            if (current->signal & ~current->blocked) {
                set_interrupt_state(intr);
                return nr > 0 ? nr : -EINTR; // if already read some data, return the count, otherwise return -EINTR
            }
        }
        buffer[nr++] = fifo_get(&fifo);

        set_interrupt_state(intr);

        if (fifo_empty(&fifo))
            break; // no more data, return what we have read so far
    }
    return nr;
}


int keyboard_wrapper(void *dev, void *buf, size_t count, idx_t idx, int flags) {
    (void)dev;
    (void)idx;
    (void)flags;

    char *buffer = (char*)buf;

    return (int)keyboard_read(dev, buffer, count);
}


void keyboard_init() {
    numlock_state = false;
    scrlook_state = false;
    capslock_state = false;
    extcode_state = false;

    fifo_init(&fifo, buffer, BUFFER_SIZE);
    spin_init(&lock, "keyboard");
    waiter = NULL;
    
    set_leds();

    set_interrupt_handler(IRQ_KEYBOARD, keyboard_handler);
    set_interrupt_mask(IRQ_KEYBOARD, true);

    device_install(DEV_CHAR, DEV_KEYBOARD, 
        NULL, "keyboard", 0,
        &(device_ops_t){NULL, (int (*)(void *, void *, size_t, idx_t, int))keyboard_wrapper, NULL});
}