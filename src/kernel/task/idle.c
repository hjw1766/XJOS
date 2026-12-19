#include <xjos/interrupt.h>
#include <xjos/debug.h>


#define LOGK(fmt, args...) DEBUGK(fmt, ##args)


void idle_thread() {
    // Kernel thread entry: explicitly enable IRQs (not restoring a saved token).
    set_interrupt_state(true);
    while (true) {
        // Keep low-level sti+hlt together: x86 guarantees an interrupt shadow
        // across the instruction following sti so a wakeup cannot be lost
        // before entering hlt.
        asm volatile(
            "sti\n\t"
            "hlt"
            :
            :
            : "memory"
        );
    }
}
