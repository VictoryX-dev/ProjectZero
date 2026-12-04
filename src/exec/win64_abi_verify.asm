; SPDX-License-Identifier: GPL-3.0-or-later
; ============================================================================
; Project Zero — Win64 ABI Canary Verification Boundary (MASM64 / ml64.exe)
; ============================================================================
; void pz_abi_checked_call(Win64AbiCallPacket* packet)
;
; Packet layout (128 bytes):
;   +0x00 : target_fn (uint64)
;   +0x08 : args[0..11] (12 * uint64)
;   +0x68 : out_rax (uint64)
;   +0x70 : out_xmm0_f64 (double)
;   +0x78 : out_violations (uint32)
;
; Violation bitmask (matches pz::exec::AbiViolation):
;   bit 0 (0x001) : kAbiClobberedRbx
;   bit 1 (0x002) : kAbiClobberedRbp
;   bit 2 (0x004) : kAbiClobberedRdi
;   bit 3 (0x008) : kAbiClobberedRsi
;   bit 4 (0x010) : kAbiClobberedR12
;   bit 5 (0x020) : kAbiClobberedR13
;   bit 6 (0x040) : kAbiClobberedR14
;   bit 7 (0x080) : kAbiClobberedR15
;   bit 8 (0x100) : kAbiClobberedXmm
;   bit 9 (0x200) : kAbiStackMismatch
; ============================================================================

CONST SEGMENT ALIGN(16)

CANARY_XMM6   QWORD 0A601C0FFEE600001h, 0A602DEADBEEF6002h
CANARY_XMM7   QWORD 0A701C0FFEE700001h, 0A702DEADBEEF7002h
CANARY_XMM8   QWORD 0A801C0FFEE800001h, 0A802DEADBEEF8002h
CANARY_XMM9   QWORD 0A901C0FFEE900001h, 0A902DEADBEEF9002h
CANARY_XMM10  QWORD 0AA01C0FFEEA00001h, 0AA02DEADBEEFA002h
CANARY_XMM11  QWORD 0AB01C0FFEEB00001h, 0AB02DEADBEEFB002h
CANARY_XMM12  QWORD 0AC01C0FFEEC00001h, 0AC02DEADBEEFC002h
CANARY_XMM13  QWORD 0AD01C0FFEED00001h, 0AD02DEADBEEFD002h
CANARY_XMM14  QWORD 0AE01C0FFEEE00001h, 0AE02DEADBEEFE002h
CANARY_XMM15  QWORD 0AF01C0FFEEF00001h, 0AF02DEADBEEFF002h

CONST ENDS

; Nonvolatile GPR canary immediates
CANARY_RBX  EQU 0B111222233334444h
CANARY_RBP  EQU 0B222333344445555h
CANARY_RDI  EQU 0B333444455556666h
CANARY_RSI  EQU 0B444555566667777h
CANARY_R12  EQU 0B555666677778888h
CANARY_R13  EQU 0B666777788889999h
CANARY_R14  EQU 0B77788889999AAAAh
CANARY_R15  EQU 0B8889999AAAABBBBh

STACK_SENTINEL EQU 0505A5F53544B3634h ; "PZ_STK64"

; Stack frame layout (total sub rsp = 138h; 8 pushes = 40h; + 8 ret = 180h -> 16-byte aligned!)
;   +0x00 .. +0x1F : 32-byte Win64 shadow space
;   +0x20 .. +0x5F : stack args[4..11] (8 * 8 = 64 bytes)
;   +0x60          : saved packet pointer
;   +0x68          : expected RSP snapshot
;   +0x70          : STACK_SENTINEL for crash-safe RSP recovery if callee shifts RSP
;   +0x78          : reserved / alignment
;   +0x80 .. +0x11F: saved caller XMM6..XMM15 (10 * 16 = 160 bytes, 16-byte aligned)
;   +0x120 .. +0x137: padding

FRAME_SIZE      EQU 138h
OFF_PACKET      EQU 060h
OFF_EXP_RSP     EQU 068h
OFF_SENTINEL    EQU 070h
OFF_SAVE_XMM6   EQU 080h

.CODE

pz_abi_checked_call PROC FRAME
    push rbx
    .pushreg rbx
    push rbp
    .pushreg rbp
    push rdi
    .pushreg rdi
    push rsi
    .pushreg rsi
    push r12
    .pushreg r12
    push r13
    .pushreg r13
    push r14
    .pushreg r14
    push r15
    .pushreg r15

    sub rsp, FRAME_SIZE
    .allocstack FRAME_SIZE

    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 00h], xmm6
    .savexmm128 xmm6, OFF_SAVE_XMM6 + 00h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 10h], xmm7
    .savexmm128 xmm7, OFF_SAVE_XMM6 + 10h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 20h], xmm8
    .savexmm128 xmm8, OFF_SAVE_XMM6 + 20h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 30h], xmm9
    .savexmm128 xmm9, OFF_SAVE_XMM6 + 30h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 40h], xmm10
    .savexmm128 xmm10, OFF_SAVE_XMM6 + 40h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 50h], xmm11
    .savexmm128 xmm11, OFF_SAVE_XMM6 + 50h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 60h], xmm12
    .savexmm128 xmm12, OFF_SAVE_XMM6 + 60h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 70h], xmm13
    .savexmm128 xmm13, OFF_SAVE_XMM6 + 70h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 80h], xmm14
    .savexmm128 xmm14, OFF_SAVE_XMM6 + 80h
    movdqa xmmword ptr [rsp + OFF_SAVE_XMM6 + 90h], xmm15
    .savexmm128 xmm15, OFF_SAVE_XMM6 + 90h

    .endprolog

    ; Save packet pointer, expected RSP, and recovery sentinel
    mov qword ptr [rsp + OFF_PACKET], rcx
    mov qword ptr [rsp + OFF_EXP_RSP], rsp
    mov rax, STACK_SENTINEL
    mov qword ptr [rsp + OFF_SENTINEL], rax

    ; Copy stack arguments args[4..11] -> [rsp + 0x20 .. 0x58]
    mov r10, rcx
    mov rax, qword ptr [r10 + 028h]
    mov qword ptr [rsp + 020h], rax
    mov rax, qword ptr [r10 + 030h]
    mov qword ptr [rsp + 028h], rax
    mov rax, qword ptr [r10 + 038h]
    mov qword ptr [rsp + 030h], rax
    mov rax, qword ptr [r10 + 040h]
    mov qword ptr [rsp + 038h], rax
    mov rax, qword ptr [r10 + 048h]
    mov qword ptr [rsp + 040h], rax
    mov rax, qword ptr [r10 + 050h]
    mov qword ptr [rsp + 048h], rax
    mov rax, qword ptr [r10 + 058h]
    mov qword ptr [rsp + 050h], rax
    mov rax, qword ptr [r10 + 060h]
    mov qword ptr [rsp + 058h], rax

    ; Load target function pointer into RAX
    mov rax, qword ptr [r10 + 000h]

    ; Load register arguments args[0..3] into both GPRs and XMM0..XMM3
    mov rcx, qword ptr [r10 + 008h]
    mov rdx, qword ptr [r10 + 010h]
    mov r8,  qword ptr [r10 + 018h]
    mov r9,  qword ptr [r10 + 020h]
    movq xmm0, rcx
    movq xmm1, rdx
    movq xmm2, r8
    movq xmm3, r9

    ; Seed distinct non-zero canary patterns into all nonvolatile GPRs
    mov rbx, CANARY_RBX
    mov rbp, CANARY_RBP
    mov rdi, CANARY_RDI
    mov rsi, CANARY_RSI
    mov r12, CANARY_R12
    mov r13, CANARY_R13
    mov r14, CANARY_R14
    mov r15, CANARY_R15

    ; Seed distinct 128-bit canary patterns into all nonvolatile XMM6..XMM15
    movdqa xmm6,  xmmword ptr [CANARY_XMM6]
    movdqa xmm7,  xmmword ptr [CANARY_XMM7]
    movdqa xmm8,  xmmword ptr [CANARY_XMM8]
    movdqa xmm9,  xmmword ptr [CANARY_XMM9]
    movdqa xmm10, xmmword ptr [CANARY_XMM10]
    movdqa xmm11, xmmword ptr [CANARY_XMM11]
    movdqa xmm12, xmmword ptr [CANARY_XMM12]
    movdqa xmm13, xmmword ptr [CANARY_XMM13]
    movdqa xmm14, xmmword ptr [CANARY_XMM14]
    movdqa xmm15, xmmword ptr [CANARY_XMM15]

    ; Invoke target guest function (RSP is 16-byte aligned prior to CALL)
    call rax

    ; Preserve guest return values in volatile scratch registers before checking
    mov r11, rax
    movdqa xmm4, xmm0
    xor r10d, r10d

    ; Verify RSP matches expected snapshot; recover cleanly via sentinel if shifted
    cmp rsp, qword ptr [rsp + OFF_EXP_RSP]
    je rsp_ok
    or r10d, 0200h ; kAbiStackMismatch
    ; Scan nearby stack slots for STACK_SENTINEL to restore frame RSP
    lea rcx, [rsp - 80h]
    lea rdx, [rsp + 80h]
    mov rax, STACK_SENTINEL
scan_sentinel:
    cmp rcx, rdx
    ja rsp_ok
    cmp qword ptr [rcx], rax
    je found_sentinel
    add rcx, 8
    jmp scan_sentinel
found_sentinel:
    sub rcx, OFF_SENTINEL
    mov rsp, rcx
rsp_ok:

    ; Verify all 8 nonvolatile GPRs
    mov rax, CANARY_RBX
    cmp rbx, rax
    je ok_rbx
    or r10d, 0001h
ok_rbx:
    mov rax, CANARY_RBP
    cmp rbp, rax
    je ok_rbp
    or r10d, 0002h
ok_rbp:
    mov rax, CANARY_RDI
    cmp rdi, rax
    je ok_rdi
    or r10d, 0004h
ok_rdi:
    mov rax, CANARY_RSI
    cmp rsi, rax
    je ok_rsi
    or r10d, 0008h
ok_rsi:
    mov rax, CANARY_R12
    cmp r12, rax
    je ok_r12
    or r10d, 0010h
ok_r12:
    mov rax, CANARY_R13
    cmp r13, rax
    je ok_r13
    or r10d, 0020h
ok_r13:
    mov rax, CANARY_R14
    cmp r14, rax
    je ok_r14
    or r10d, 0040h
ok_r14:
    mov rax, CANARY_R15
    cmp r15, rax
    je ok_r15
    or r10d, 0080h
ok_r15:

    ; Verify full 128-bit preservation of XMM6..XMM15
    movdqa xmm0, xmm6
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM6]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm7
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM7]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm8
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM8]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm9
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM9]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm10
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM10]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm11
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM11]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm12
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM12]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm13
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM13]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm14
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM14]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    jne bad_xmm

    movdqa xmm0, xmm15
    pcmpeqb xmm0, xmmword ptr [CANARY_XMM15]
    pmovmskb eax, xmm0
    cmp eax, 0FFFFh
    je ok_xmm

bad_xmm:
    or r10d, 0100h ; kAbiClobberedXmm
ok_xmm:

    ; Write outputs into Win64AbiCallPacket
    mov rdx, qword ptr [rsp + OFF_PACKET]
    mov qword ptr [rdx + 068h], r11
    movsd qword ptr [rdx + 070h], xmm4
    mov dword ptr [rdx + 078h], r10d

    ; Restore caller XMM6..XMM15
    movdqa xmm6,  xmmword ptr [rsp + OFF_SAVE_XMM6 + 00h]
    movdqa xmm7,  xmmword ptr [rsp + OFF_SAVE_XMM6 + 10h]
    movdqa xmm8,  xmmword ptr [rsp + OFF_SAVE_XMM6 + 20h]
    movdqa xmm9,  xmmword ptr [rsp + OFF_SAVE_XMM6 + 30h]
    movdqa xmm10, xmmword ptr [rsp + OFF_SAVE_XMM6 + 40h]
    movdqa xmm11, xmmword ptr [rsp + OFF_SAVE_XMM6 + 50h]
    movdqa xmm12, xmmword ptr [rsp + OFF_SAVE_XMM6 + 60h]
    movdqa xmm13, xmmword ptr [rsp + OFF_SAVE_XMM6 + 70h]
    movdqa xmm14, xmmword ptr [rsp + OFF_SAVE_XMM6 + 80h]
    movdqa xmm15, xmmword ptr [rsp + OFF_SAVE_XMM6 + 90h]

    ; Standard Win64 epilog
    add rsp, FRAME_SIZE
    pop r15
    pop r14
    pop r13
    pop r12
    pop rsi
    pop rdi
    pop rbp
    pop rbx
    ret
pz_abi_checked_call ENDP

END
