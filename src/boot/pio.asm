; One ATA PIO sector reader shared by boot.asm (16-bit) and loader.asm (32-bit).
; The includer sets [BITS 16] or [BITS 32]; this file must not set it.
;
; in : ECX = 28-bit LBA, BL = sector count (1..255), EDI = destination (in ES)
; out: CF = 0 on success, CF = 1 on device error or timeout
;      EDI advanced by count * 512
; keeps: EBX, ECX, ESI;  destroys: EAX, EDX

ata_read_sectors:
    push eax
    push ebx
    push ecx
    push edx
    push esi
    push ebp

    mov ebp, ebx                ; hang on to the sector count

    mov dx, ATA_SECCOUNT
    mov al, bl
    out dx, al
    mov dx, ATA_LBA0
    mov al, cl
    out dx, al
    mov dx, ATA_LBA1
    mov al, ch
    out dx, al
    shr ecx, 16
    mov dx, ATA_LBA2
    mov al, cl
    out dx, al
    mov dx, ATA_DRIVE
    and cl, 0b0000_1111         ; LBA bits 24..27, master drive
    mov al, 0xE0
    or al, cl
    out dx, al

    mov dx, ATA_STATUS          ; 400 ns settle: four status reads
    in al, dx
    in al, dx
    in al, dx
    in al, dx

    mov dx, ATA_CMD
    mov al, ATA_CMD_READ
    out dx, al

    cld
    mov si, bp
.sector:
    call ata_wait_drq
    jc .fail
    mov dx, ATA_DATA
    mov cx, 256
    rep insw                    ; ES:DI += 512
    dec si
    jnz .sector

    clc
    jmp .done
.fail:
    stc
.done:
    pop ebp
    pop esi
    pop edx
    pop ecx
    pop ebx
    pop eax
    ret

; Wait until the drive offers a data block for the next sector.
; out: CF = 0 when DRQ is set, CF = 1 on ERR/DF or after ATA_POLL_MAX polls
; clobbers: EAX, EDX
ata_wait_drq:
    push ecx
    mov ecx, ATA_POLL_MAX
.poll:
    mov dx, ATA_STATUS
    in al, dx
    test al, ATA_SR_BSY
    jnz .again
    test al, ATA_SR_ERR | ATA_SR_DF
    jnz .err
    test al, ATA_SR_DRQ
    jnz .ready
.again:
    dec ecx
    jnz .poll
    stc
    jmp .out
.err:
    stc
    jmp .out
.ready:
    clc
.out:
    pop ecx
    ret
