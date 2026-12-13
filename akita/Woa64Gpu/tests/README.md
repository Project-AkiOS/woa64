# Woa64Gpu host tests

Small, quick tests of `Woa64Gpu.c`'s bookkeeping on the Linux host (WSL), without the phone:

    bash Woa64Gpu/tests/run.sh

`run.sh` compiles `gpu_test.c` (which `#include`s `../Woa64Gpu.c` unmodified) and `kshim/kshim.c` with clang,
AddressSanitizer and UndefinedBehaviorSanitizer into a temporary directory and runs it (about 3 s). Each test prints
`ok`, `FAIL`, `KNOWN` (a documented suspected driver bug, expected to fail) or `XPASS` (a KNOWN test that now
passes: drop its mark); the run exits non-zero only on `FAIL` or a sanitizer report. `CC=gcc` works too.

- `kshim/` is a thin fake kernel: just the declarations the driver uses (`ntifs.h`, `wdf.h`) and their host versions
  (`kshim.c`). Allocations are counted per kind so every test also checks that nothing was left allocated; pages get
  fake physical addresses (MDL pages non-adjacent); register mappings are plain arrays with read/write hooks; time is a
  virtual clock moved by stalls and timed waits. `kshim.h` holds the test controls (fault injection, hooks).
- There is no firmware model. A test that needs the GPU to answer (the job's number stored, a fault or a tiler
  out-of-memory event raised) does that one thing by hand from a doorbell or poll hook.

Covered: buffer objects and the client address space (rounding, page-table entries and permissions, no overlap,
2 MiB placement, free and slot reuse, count and byte quotas, error paths returning everything), the driver's own page
tables, the tiler heap (chunk alignment and list, partial failure, growth up to the chunk limit), stream submission
(padding to a ring line, wraparound, command-array bounds at every alignment), the wait's outcomes (completion,
MMU raw status with fault status 0, MMU fault, fatal and recoverable stream errors, timeout, tiler OOM growth or
not), and the IOCTL input checks.

Not covered (would need a firmware model or the real device): bring-up steps 1 to 11 (`GpuRun`, `Stage2a`, `Stage2b`,
the firmware file loader), a restart that brings the GPU back (here the PMU reads "off", so a restart leaves the device
`Broken`), the interrupt path (`GpuIsr`, `GpuDpc`, waits woken by the interrupt), the self-test, KMDF device creation and
the registry.
