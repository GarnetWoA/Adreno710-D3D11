#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
src=$PWD
kmd=${GARNET_KMD:-$src/../Adreno710-KMD}/drivers/garnet-wddm
p=$src/.deps/inputs
out=${GARNET_UMD_OUT:?set it to the directory of this build}
[[ $out == /* ]] || { echo "Use an absolute GARNET_UMD_OUT"; exit 1; }
mkdir -p -m700 "$out"
for f in src dxvk triton inc garnet_d3d11umd.dll; do
  [[ ! -e $out/$f && ! -L $out/$f ]] || { echo "$out/$f exists: use a new directory"; exit 1; }
done
export TMPDIR=$out
bash inputs.sh | diff -u inputs.sha256 -
cc=$(ls -d "$HOME"/.local/opt/llvm-mingw-20261215*/bin)/aarch64-w64-mingw32-clang
ov=$p/probe/build/ov
bash backend.sh > "$out/dxvk.log" 2>&1
I=$out/src
T=$out/triton
up=src/virtio/neptune/triton
mkdir -p "$T"
cp -r "$p/dl/utmmesa/dev_neptune-next/$up"/{include,gen,translate,workaround} "$T/"
cp "$p/dl/utmmesa/neptune/$up/tritonDxbc.c" "$T/"
patch -p1 -d "$T" < triton.patch
patch -p1 -d "$T" < dxbc.patch
cd "$T"
python3 -I gen/triton_ddi_gen.py --outdir .
python3 -I "$src/tables.py" > tables.inc
flags=(-O2 -isystem "$ov" -Iinclude -Itranslate -Iworkaround -I. -DTRITON_LAYER_NO_WINSYS -D_WIN32_WINNT=0xa00 -DNOMINMAX -include "$src/headers.h")
objs=()
for f in translate/triton{ResourceOps,Error,View,State,InputLayout,Query,Format,Caps,Shader,HostCaps,Blt}.c workaround/tritonWa{Om,Shader,Caps,Registry}.c tritonDdiGen_translate.c tritonDxbc.c; do
  "$cc" -std=gnu2x "${flags[@]}" -c "$f" -o "${f##*/}.o"
  objs+=("${f##*/}.o")
done
"$cc++" -std=c++20 "${flags[@]}" -iquote "$kmd" -I"$out/inc" -I"$I/include/vulkan/include" -c "$src/driver.cpp" -o driver.o
"$cc++" -std=c++20 -O2 -w -DDXVK_BUILD_UMD -DNOMINMAX -D_WIN32_WINNT=0xa00 -I"$I/include" -I"$I/include/vulkan/include" -I"$I/include/spirv/include" -I"$I/src/dxgi" -I"$I/src/d3d11" -I"$out/inc" -I"$I/subprojects/dxbc-spirv" -c "$src/backend.cpp" -o backend.o
link=(-static -s -Wl,--no-insert-timestamp -iquote "$kmd")
mapfile -t o < <(find "$out/dxvk/src/d3d11/"*.p "$out/dxvk/src/dxgi/"*.p -name '*.obj' ! -name '*version*' ! -name '.._dxgi_*' ! -name 'dxgi_main*' | LC_ALL=C sort)
mapfile -t libs < <(find "$out/dxvk" -name '*.a' ! -name '*.dll.a' | LC_ALL=C sort)
"$cc++" -shared "${link[@]}" -o "$out/garnet_d3d11umd.dll" driver.o backend.o "${objs[@]}" "${o[@]}" -Wl,--start-group "${libs[@]}" -Wl,--end-group -lgdi32 -lversion -lsetupapi -lole32 -ldxguid -Wl,--exclude-all-symbols
"$cc++" -std=c++20 -O2 -isystem "$ov" "${link[@]}" "$src/umd_test.cpp" -ld3dcompiler_47 -o "$out/umd_test.exe"
"$cc++" -std=c++20 -O2 -w -isystem "$ov" "${link[@]}" "$src/umd_rt_test.cpp" -ld3dcompiler_47 -lgdi32 -o "$out/umd_rt_test.exe"
"$cc++" -std=c++20 -O2 -w -isystem "$ov" "${link[@]}" "$src/rt_test.cpp" -lgdi32 -ld3d11 -ldxgi -ld3dcompiler_47 -luser32 -o "$out/rt_test.exe" # gdi32 first: d3d11.dll exports D3DKMTQueryAdapterInfo too
cd "$src"
bash check.sh
