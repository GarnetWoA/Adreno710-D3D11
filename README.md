# Native ARM64 D3D11 user-mode driver

[GarnetWoA](https://github.com/GarnetWoA/GarnetWoA) · [Installation guide](https://github.com/GarnetWoA/GarnetWoA/blob/main/docs/INSTALL.md)

Development source for the [Adreno 710 graphics stack](https://github.com/GarnetWoA/GarnetWoA#graphics). A standalone checkout lacks some required build inputs.

`garnet_d3d11umd.dll` = Triton DDI translation + DXVK, on Turnip (`libvulkan_freedreno.dll`, loaded from the same directory).
OBSERVED (phone, 2026-12-24, installed by the INF): on the system d3d11.dll offscreen, shared and keyed mutex pass, window; since
builds 20 to 25 also dwm, explorer and normal programs. See [GPU driver notes](https://github.com/GarnetWoA/GarnetWoA/blob/main/docs/informes/GPU_UMD.md).

## Modes

- Runtime: `OpenAdapter10_2` with adapter callbacks. Turnip gets the runtime's device and callback table through
  `tu_umd.h` (private pNext) and borrows both. Caps come from DXVK on a Turnip without kernel, once per process.
- Standalone: no adapter callbacks (`umd_test.exe`) or a Vulkan client. D3DKMT device of its own.

Threads: every runtime callback happens on the thread that is inside a DDI call on that device; the documented default, no
FREETHREADED needed. DXVK's command and submission threads and its compiler threads are gone (`runtime.patch`; no graphics
pipeline libraries, so a new state combination compiles in its first draw). Its completion thread stays: it waits on an event
armed at submit and its frees are done by the next DDI call that allocates, frees or submits. Turnip asks the driver before
each callback; a foreign thread is refused and logged (`BUG:`).

Shared surfaces and back buffers: the DDI thread calls `pfnAllocateCb` with the runtime's resource and `struct gw_surface`
(`surface.h`: linear, pitch 256, height padded to 4); Turnip only maps the allocation. Destroy: flush, GPU idle, unmap,
`pfnDeallocateCb`. Primaries must match the screen; optional ones fall back to NO_SCANOUT. Written primaries travel on the
command buffer. Windows rotates its kernel allocations with the buffers: a destroyed buffer frees what it stands for now. Present: submit, then `pfnPresentCb` on
the same context, so the order on the context replaces a CPU wait. Success always means one `pfnPresentCb`; no allocation:
DXGI_ERROR_INVALID_CALL; subresources or stereo: DXGI_ERROR_UNSUPPORTED.
Several surfaces (`pfnPresent1`, DirectComposition): all submitted, only the last goes to `pfnPresentCb`, as Microsoft documents. Refusing them made
XAML programs drop and create the device in a loop (OBSERVED 2026-12-24).

Device loss: a failed submit, wait or recording marks DXVK's device lost. From then on dispatching, flushing and waiting throw, the
DDI guard reports DEVICEREMOVED, and no command memory is recorded into again. `host/faults.py` runs these paths against stubs.

Refused and logged: shared depth, buffers, staging, video, mips, arrays, MSAA; tiled, cross-adapter and protected resources.
Overlays: none.

## Settings

Environment `GARNET_UMD_<NAME>`, else REG_SZ in `HKLM\SOFTWARE\Garnet\Umd`:

| env | value | effect |
|---|---|---|
| `GARNET_UMD_LOG` | `Log` | log file; the process's user must be able to write it (DWM: `Window Manager\DWM-n`) |
| `GARNET_UMD_DDI21` | `Ddi21` | `1`: also offer DDI 2.1 (sync tokens) |
| `GARNET_UMD_INTINPUT` | `IntInput` | `0`: integer vertex inputs read as float again (before 0.0.47) |
| `GARNET_UMD_CAP110` | `Cap110` | `0`: offer feature level 11_1 although its forced sample count does not work |
| `GARNET_UMD_FREETHREADED` | `FreeThreaded` | `1`: claim FREETHREADED (experiment; entries stay serialized) |

Turnip reads DWORD `ForceSysmem` in `HKLM\SOFTWARE\GarnetWddm` at device open: nonzero = `TU_DEBUG=sysmem`; absent or unreadable = off.
Restart the process to turn it off again.

## Build and test

Run `bash host/test.sh` on Linux. The sibling `Adreno710-KMD` owns
`drivers/garnet-wddm/surface.h` and the display implementation used by the ABI test.
Set `GARNET_KMD` to an absolute checkout path for a different location.
The host tests read `.deps/umd` (prepared `triton/` and `src/src/`) and
`.deps/mesa` (patched Mesa tree). Use local links or set `GARNET_UMD_OUT`
and `GARNET_MESA` to absolute paths. Test binaries are temporary.

For a full offline build, link `.deps/inputs` to the input tree below,
`.deps/host` to the shader tools prefix and `.deps/mesa` to the patched
Mesa tree. Use a fresh output on the same filesystem as `.deps/dxvk-cache`:

```bash
export GARNET_UMD_OUT="$(mktemp -d "$PWD/.deps/build.XXXXXXXX")"
GARNET_CACHE=1 ./build.sh
./host/test.sh
```

`GARNET_CACHE=1` leaves shader persistence to Turnip, as in WDDM packages.
DXVK files are verified and hard-linked from `.deps/dxvk-cache/<hash>`.
Never edit them in place. Build Turnip separately in Adreno710-Mesa.

Test programs, next to the two DLLs: `umd_test.exe` (standalone), `umd_rt_test.exe [private]` (plays the runtime over D3DKMT;
without `private` it needs a miniport with GGW2), `rt_test.exe [frames] [shared] [keyed] [window]` (system d3d11.dll; needs the
INF to install both DLLs). They stop at the first failure with a nonzero exit code.

## Offline inputs

Use llvm-mingw 20261215 UCRT (clang 23.1.8), Meson/Ninja, Python 3, GNU patch,
llvm-readobj and `bin/glslang` with its libraries under `.deps/host`.
Mesa supplies `src/freedreno/vulkan/{tu_umd.h,garnet_gpu_abi.h,tu_knl_win32.cc}`.
`inputs.sh` checksums these four groups under `.deps/inputs` in order (`inputs.sha256`):

1. utmapp/mesa 077b69f8cf42d05b519fa932d50d68b729fe7451, `dl/utmmesa/dev_neptune-next/src/virtio/neptune/triton/{gen,include,translate,workaround}`. `triton.patch`: C++ linkage, logs repeated stubs.
2. utmapp/mesa 68b837cda82b83e4778f60dc40b471b0545ea9c3, `dl/utmmesa/neptune` same prefix, `tritonDxbc.c`. `dxbc.patch`: ABI, no Neptune shader edits. Stream output and signature reconstruction need Windows validation.
3. DXVK 3.2.1 `dl/dxvk321/src`, 83247ae03db742faee609d31619a86dcdbfe0a3e plus submodules. `umd.patch` from anonymix007/dxvk 086cea5b0008506d2c0779722f088998b0f00982; `meson.patch`, `offscreen.patch`, `runtime.patch` (runtime allocations, written primaries) are ours.
4. Microsoft SDK/WDK 26100 headers in `probe/build/ov`; sizes checked by `layout_assert.h`.

Read, not built: `triton/winsys/tritonDxgi.c` of 1 (sha256 `7938b8f53ee5fc811accff5770c3c691743477aff269d9f94727a74b8cc67b57`);
rotate and blt in `driver.cpp` follow it.

## License

Original project code and documentation are available under the [MIT license](LICENSE).
Keep the copyright and permission notices when redistributing copies or substantial portions.
Preserve the [third-party notices](NOTICES) for Triton, DXVK and other components.
