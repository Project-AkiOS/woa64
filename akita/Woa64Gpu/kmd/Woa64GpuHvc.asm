;
; Woa64GpuHvc.asm: bring-up trace point for the EL2 monitor (hvc #0x415A, x0 = 4-char tag, x1/x2 = values).
; Only called when the service's Parameters\MonitorTrace value is 1 (see Woa64Gpu.c).
; Woa64GpuCacheClean (x0 = address, x1 = bytes): clean and invalidate the data caches to the point of coherency over
; the range (DC CIVAC by line, the line size from CTR_EL0), then DSB SY. The GPU does not snoop the processors.
;
; SPDX-License-Identifier: BSD-2-Clause-Patent
;
        AREA    |.text|, CODE, READONLY
        EXPORT  Woa64GpuHvcTrace
        EXPORT  Woa64GpuCacheClean

Woa64GpuHvcTrace PROC
        hvc     #0x415A
        ret
        ENDP

Woa64GpuCacheClean PROC
        cbz     x1, CleanDone
        mrs     x3, ctr_el0
        ubfx    x3, x3, #16, #4         ; DminLine: log2 of the smallest data line, in words
        mov     x2, #4
        lsl     x2, x2, x3              ; bytes
        add     x1, x0, x1              ; the end
        sub     x3, x2, #1
        bic     x0, x0, x3              ; the first line
CleanLine
        dc      civac, x0
        add     x0, x0, x2
        cmp     x0, x1
        blo     CleanLine
CleanDone
        dsb     sy
        ret
        ENDP

        END
