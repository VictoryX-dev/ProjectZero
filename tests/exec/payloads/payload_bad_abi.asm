; SPDX-License-Identifier: GPL-3.0-or-later
OPTION CASEMAP:NONE

.code

; Negative test payload: intentionally clobbers nonvolatile R13 and XMM8
; while preserving RSP and returning cleanly, to verify Win64 ABI checker.
pz_bad_abi_clobber PROC FRAME
    .endprolog
    mov r13, 0BAD0C0DEh
    movq xmm8, r13
    mov eax, 42
    ret
pz_bad_abi_clobber ENDP

END
