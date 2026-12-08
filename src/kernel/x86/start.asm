[bits 32]

extern kernel_init
extern gdt_init
extern memory_init
extern console_init
extern device_init

global _start
; loader.asm enters here with EBX = boot_info_t * (see include/xjos/boot_info.h)
_start:
    mov esp, 0x90000            ; boot stack (BOOT_STACK_TOP), keep off page tables/bitmap
    call device_init
    call console_init
    call gdt_init

    push ebx                    ; boot_info_t *
    call memory_init
    add esp, 4

    call kernel_init

    jmp $
