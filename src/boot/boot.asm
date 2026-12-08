[org 0x7c00]
[bits 16]
%include "src/boot/defs.inc"

; The BIOS loads this sector at 0x7c00. All it does now: read the loader
; header from LBA 2, check that it is a valid loader image, read the rest of
; the loader and hand over to the entry point named by the header.
start:
    mov ax, 3
    int 0x10                    ; 80x25 text mode
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7c00
    cld

    mov si, msg_boot
    call print

    mov ecx, LOADER_LBA
    mov bl, 1
    mov edi, LOADER_LOAD
    call ata_read_sectors
    jc fail_disk

    cmp word [LOADER_LOAD], 0x55aa
    jne fail_loader

    mov ax, [LOADER_LOAD + 2]   ; sectors the header claims
    cmp ax, 2
    jb fail_loader
    cmp ax, LOADER_MAX_SEC
    ja fail_loader
    mov si, ax

    mov bx, ax                  ; entry must stay inside the image
    shl bx, 9
    mov ax, [LOADER_LOAD + 4]
    cmp ax, bx
    jae fail_loader

    dec si
    jz .run
    mov ecx, LOADER_LBA + 1
    mov bx, si
    mov edi, LOADER_LOAD + 512
    call ata_read_sectors
    jc fail_disk

.run:
    mov ax, [LOADER_LOAD + 4]
    add ax, LOADER_LOAD
    push 0
    push ax
    retf

fail_disk:
    mov si, msg_disk
    jmp fail
fail_loader:
    mov si, msg_loader
fail:
    call print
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

msg_boot:   db "Booting XJOS...", 0x0d, 0x0a, 0
msg_disk:   db "Boot error: disk read failed", 0x0d, 0x0a, 0
msg_loader: db "Boot error: bad loader header", 0x0d, 0x0a, 0

%include "src/boot/pio.asm"

    times 510-($-$$) db 0
    dw 0x55aa
