#!/bin/bash
set -eu
cd "${GARNET_UMD_OUT:?set it to the directory of this build}"
for f in garnet_d3d11umd.dll umd_test.exe umd_rt_test.exe rt_test.exe; do
  llvm-readobj --file-headers --coff-exports --coff-imports "$f" > "$f.pe"
  grep -q IMAGE_FILE_MACHINE_ARM64 "$f.pe"
  [[ $f == rt_test.exe ]] && continue # the only one that is meant to use the system runtime
  ! grep -Ei 'Name: (d3d11|dxgi|vulkan-1|libc\+\+|libunwind)\.dll' "$f.pe" || exit 1
done
grep -q 'Name: OpenAdapter10_2' garnet_d3d11umd.dll.pe
sha256sum garnet_d3d11umd.dll umd_test.exe umd_rt_test.exe rt_test.exe
