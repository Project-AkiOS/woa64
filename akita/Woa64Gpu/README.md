# Woa64Gpu

The Pixel 8a Mali-G715 for Windows 10 Mobile, in one place:

- `kmd/` the kernel driver (Woa64Gpu.sys) and its interfaces: w64gpu.h for user mode (\\.\Woa64Gpu), w64csf.h for
  other kernel drivers (a table of direct calls; Woa64Gpu stays the GPU's only owner); `kmd/tests/` its host tests
  (`bash kmd/tests/run.sh`)
- `compiler/` the shader compiler (w64gpucc): a vendored subset of Mesa under an interface of our own, and the
  DXBC front end (`bash compiler/build.sh test`)
- `test/` the on-device test program (Woa64GpuTest.exe)
- `umd/` the Direct3D user-mode driver (Woa64GpuUmd.dll). Stage 1: a pass-through to the system's software
  rasterizer that counts the DDI calls and reports them to the miniport (`bash umd/build.sh test`; a boot's census:
  `python3 umd/census.py LOG`). Stage 2 observes and compiles every shader in-process. Stage 3 step A: dwm's
  UMD builds one replay job (umd/w64rj.h, umd/replay.c, descriptors packed with Mesa's genxml headers) and the
  miniport runs it on the Mali through w64csf.h (..\Woa64Display\Woa64Replay.c: traces RPL*, files
  C:\Data\Woa64Replay-A0.*); A0 is a clear and one triangle of the compiler's test shaders into a BGRA8 target

`ak --target woa64 drivers Woa64Gpu Woa64GpuTest Woa64GpuUmd` builds the three binaries (devices/akita/device.toml names
their directories).
