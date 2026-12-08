[org 0x1000]
[bits 16]
%include "src/boot/defs.inc"

KERNEL_SECTORS equ (KERNEL_SIZE + 511) / 512

; Second stage, loaded at LOADER_LOAD by boot.asm.
;
; Header contract with boot.asm:
;   +0  dw 0x55aa     magic
;   +2  dw sectors    total loader sectors, must be <= LOADER_MAX_SEC
;   +4  dw entry      entry offset, added to LOADER_LOAD
;   +6  dw 0          reserved
;   +8  dd KERNEL_SIZE  bytes of build/system.bin (from the makefile)
header:
    dw 0x55aa
    dw (loader_end - $$ + 511) / 512
    dw (loader_entry - $$)
    dw 0
    dd KERNEL_SIZE

loader_entry:
    mov ax, 3
    int 0x10
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, (BOOT_STACK_TOP & 0xFFFF)   ; real-mode view, ss=0
    cld

    mov si, msg_loader
    call print

    call a20_enable
    jc a20_fail

    call detect_memory
    jc mem_fail

    mov si, msg_ok
    call print
    jmp to_protected

a20_fail:
    mov si, msg_a20
    jmp die16
mem_fail:
    mov si, msg_mem
die16:
    call print
    hlt
    jmp $

print:
    mov ah, 0x0e
.next:
    lodsb
    test al, al
    jz .done
    int 0x10
    jmp .next
.done:
    ret

; Gate A20 through the fast port, then ask the BIOS, then verify by watching
; for an alias between 0x000500 and 0x100500.
a20_enable:
    in al, 0x92
    or al, 0b0000_0010
    and al, 0b1111_1110
    out 0x92, al

    mov ax, 0x2401
    int 0x15

    push ds
    push es
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov word [es:0x0500], 0x0000
    mov ax, 0xFFFF
    mov ds, ax
    mov word [ds:0x0510], 0xFFFF
    xor ax, ax
    mov ds, ax
    cmp word [es:0x0500], 0xFFFF
    pop es
    pop ds
    je .off
    clc
    ret
.off:
    stc
    ret

; E820: entries are 20 bytes, written to ARDS_BUF_ADDR, count capped at
; ARDS_MAX. Some BIOSes signal the end with CF, others with EBX == 0.
detect_memory:
    push eax
    push ebx
    push ecx
    push edx
    push es
    push di

    xor ax, ax
    mov es, ax
    xor ebx, ebx
    xor ecx, ecx
    mov di, ARDS_BUF_ADDR
    mov dword [ards_count], 0
    mov edx, 0x534d4150

.next:
    mov eax, 0xE820
    mov ecx, 20
    int 0x15
    jc .done
    cmp eax, 0x534d4150
    jne .fail

    inc dword [ards_count]
    cmp dword [ards_count], ARDS_MAX
    ja .fail
    add di, 20
    test ebx, ebx
    jz .done
    jmp .next

.done:
    pop di
    pop es
    pop edx
    pop ecx
    pop ebx
    pop eax
    clc
    ret
.fail:
    pop di
    pop es
    pop edx
    pop ecx
    pop ebx
    pop eax
    stc
    ret

to_protected:
    cli
    lgdt [gdt_ptr]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    jmp dword CODE_SEL:protected_mode

gdt_ptr:
    dw gdt_limit
    dd gdt_base
gdt_base:
    dq 0                        ; null descriptor
gdt_code:
    dw memory_limit & 0xffff
    dw 0x0000
    db 0x00
    db 0b1001_1010              ; present, ring0, code, readable
    db 0b1100_1111              ; 4K granularity, 32-bit
    db 0x00
gdt_data:
    dw memory_limit & 0xffff
    dw 0x0000
    db 0x00
    db 0b1001_0010              ; present, ring0, data, writable
    db 0b1100_1111
    db 0x00
gdt_limit equ $ - gdt_base - 1
memory_limit equ ((1024 * 1024 * 1024 * 4) / (1024 * 4)) - 1

[bits 32]
%include "src/boot/pio.asm"

protected_mode:
    mov ax, DATA_SEL
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, BOOT_STACK_TOP

    call idt_install            ; fail loudly if nothing else is up yet
    call load_kernel
    call build_boot_info

    mov ebx, BOOT_INFO_ADDR
    mov eax, KERNEL_LOAD
    push CODE_SEL
    push eax
    retf

; Install IDT_ENTRIES ring-0 interrupt gates that all point at their own stub.
idt_install:
    push eax
    push ecx
    push esi

    mov esi, isr_table
    xor ecx, ecx
.build:
    mov eax, [esi + ecx * 4]
    mov [IDT_ADDR + ecx * 8 + 0], ax
    mov word [IDT_ADDR + ecx * 8 + 2], CODE_SEL
    mov byte [IDT_ADDR + ecx * 8 + 4], 0
    mov byte [IDT_ADDR + ecx * 8 + 5], 0x8e
    shr eax, 16
    mov [IDT_ADDR + ecx * 8 + 6], ax
    inc ecx
    cmp ecx, IDT_ENTRIES
    jb .build

    mov word [idt_descriptor], IDT_ENTRIES * 8 - 1
    mov dword [idt_descriptor + 2], IDT_ADDR
    lidt [idt_descriptor]

    pop esi
    pop ecx
    pop eax
    ret

%assign v 0
%rep IDT_ENTRIES
isr_ %+ v:
    push v
    jmp early_int
%assign v v + 1
%endrep

isr_table:
%assign v 0
%rep IDT_ENTRIES
    dd isr_ %+ v
%assign v v + 1
%endrep

; No IDT existed before this point; if anything faults while the kernel is
; being loaded, say so on the VGA text buffer and stop instead of triple
; faulting into a silent reboot.
early_int:
    pop eax                     ; vector
    mov ebx, 0xB8000
    mov word [ebx + 0], 0x4F45
    mov word [ebx + 2], 0x4F41
    mov word [ebx + 4], 0x4F52
    mov word [ebx + 6], 0x4F4C
    mov word [ebx + 8], 0x4F59
    mov word [ebx + 10], 0x4F20
    mov word [ebx + 12], 0x4F45
    mov word [ebx + 14], 0x4F58
    mov word [ebx + 16], 0x4F43
    mov word [ebx + 18], 0x4F20
    mov ecx, eax
    shr al, 4
    call .hex
    mov word [ebx + 20], ax
    mov eax, ecx
    and al, 0x0f
    call .hex
    mov word [ebx + 22], ax
    jmp .halt
.hex:
    and eax, 0x0f
    add eax, '0'
    cmp eax, '9'
    jbe .digit
    add eax, 7
.digit:
    or eax, 0x4F00
    ret
.halt:
    cli
    hlt
    jmp .halt

; Read KERNEL_SECTORS sectors starting at KERNEL_LBA to KERNEL_LOAD, in
; blocks of at most KERNEL_BLOCK sectors, without over-reading the image.
load_kernel:
    mov dword [io_lba], KERNEL_LBA
    mov dword [io_remaining], KERNEL_SECTORS
    mov edi, KERNEL_LOAD
.loop:
    mov eax, [io_remaining]
    test eax, eax
    jz .done

    mov ebx, KERNEL_BLOCK
    cmp eax, ebx
    jae .go
    mov ebx, eax
.go:
    mov ecx, [io_lba]
    call ata_read_sectors
    jc .fail

    add [io_lba], ebx           ; ata_read_sectors keeps EBX
    sub [io_remaining], ebx
    jmp .loop
.done:
    ret
.fail:
    mov ebx, 0xB8000
    mov word [ebx + 0], 0x4F45  ; E
    mov word [ebx + 2], 0x4F52  ; R
    mov word [ebx + 4], 0x4F52  ; R
    cli
    hlt
    jmp $

build_boot_info:
    mov dword [BOOT_INFO_ADDR + 0], BOOT_MAGIC
    mov dword [BOOT_INFO_ADDR + 4], BOOT_VERSION
    mov dword [BOOT_INFO_ADDR + 8], ARDS_BUF_ADDR
    mov eax, [ards_count]
    mov [BOOT_INFO_ADDR + 12], eax
    mov dword [BOOT_INFO_ADDR + 16], KERNEL_LOAD
    mov dword [BOOT_INFO_ADDR + 20], KERNEL_SIZE
    mov dword [BOOT_INFO_ADDR + 24], KERNEL_SECTORS
    mov eax, (loader_end - $$ + 511) / 512
    mov [BOOT_INFO_ADDR + 28], eax
    ret

ards_count:     dd 0
io_lba:         dd 0
io_remaining:   dd 0
idt_descriptor: dw 0
                dd 0

loader_end:

msg_loader: db "Loading XJOS...", 0x0d, 0x0a, 0
msg_ok:     db "Entering protected mode...", 0x0d, 0x0a, 0
msg_a20:    db "Boot error: A20 gate is closed", 0x0d, 0x0a, 0
msg_mem:    db "Boot error: E820 memory map unusable", 0x0d, 0x0a, 0
