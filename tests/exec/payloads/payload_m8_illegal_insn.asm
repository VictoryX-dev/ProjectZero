; SPDX-License-Identifier: GPL-3.0-or-later
OPTION CASEMAP:NONE

.code

; Negative diagnostic payload: executes x86-64 UD2 (0F 0B) to trigger
; EXCEPTION_ILLEGAL_INSTRUCTION (0xC000001D) so ExecutionEngine::invoke_seh_guarded
; captures faulting RVA and instruction bytes into CompatibilityDiagnostics.
pz_m8_trigger_ud2 PROC FRAME
    .endprolog
    ud2
    mov eax, 1
    ret
pz_m8_trigger_ud2 ENDP

END
