/* lockstep_guest.c layout: raw binary at 0x10000, bench_main first. SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(bench_main)
SECTIONS {
  . = 0x10000;
  .text : { *(.text.bench_main) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
}
