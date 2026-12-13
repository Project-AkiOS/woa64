# Woa64Gpu

The Pixel 8a Mali-G715 for Windows 10 Mobile, in one place:

- `kmd/` the kernel driver (Woa64Gpu.sys) and its interface (w64gpu.h); `kmd/tests/` its host tests
  (`bash kmd/tests/run.sh`)
- `compiler/` the shader compiler (w64gpucc): a vendored subset of Mesa under an interface of our own, and the
  DXBC front end (`bash compiler/build.sh test`)
- `test/` the on-device test program (Woa64GpuTest.exe)

`ak --target woa64 drivers Woa64Gpu Woa64GpuTest` builds the two binaries (devices/akita/device.toml names
their directories).
