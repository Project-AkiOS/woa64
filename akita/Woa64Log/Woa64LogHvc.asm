;
; Woa64LogHvc.asm: the bring-up EL2 monitor's trace call (see Woa64Log.c).
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64LogHvcTrace
        EXPORT  Woa64LogHvcSerial

; a bring-up trace line in the monitor's log: x0 = 4-character tag, x1, x2 = values
Woa64LogHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

; the monitor's serial port: x0 -> eight 64-bit words, the call's x0-x7 in and out
;   in:  [0] 1 send ([1] the number of bytes, up to 48; [2..7] the bytes) / 2 receive
;   out: [0] bytes taken / received ([1..6] the bytes received)
Woa64LogHvcSerial PROC
        mov     x9, x0
        ldp     x0, x1, [x9]
        ldp     x2, x3, [x9, #16]
        ldp     x4, x5, [x9, #32]
        ldp     x6, x7, [x9, #48]
        hvc     #0x415C
        stp     x0, x1, [x9]
        stp     x2, x3, [x9, #16]
        stp     x4, x5, [x9, #32]
        stp     x6, x7, [x9, #48]
        ret
        ENDP

        END
