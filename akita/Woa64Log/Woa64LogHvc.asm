;
; Woa64LogHvc.asm: the bring-up EL2 monitor's trace call (see Woa64Log.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64LogHvcTrace

; a bring-up trace line in the monitor's log: x0 = 4-character tag, x1, x2 = values
Woa64LogHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

        END
