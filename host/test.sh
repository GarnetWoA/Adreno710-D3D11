#!/bin/bash
set -eu
cd "$(dirname "$0")"
inputs=${GARNET_UMD_OUT:-../.deps/umd}
mesa=${GARNET_MESA:-../.deps/mesa}
kmd=${GARNET_KMD:-../../Adreno710-KMD}/drivers/garnet-wddm
out=$(mktemp -d "${TMPDIR:-/tmp/opencode}/d3d11-host.XXXXXXXX")
trap 'rm -rf "$out"' EXIT
export TMPDIR="$out"
cc -I. -UNDEBUG -I"$inputs/triton/translate" -fsanitize=address,undefined -O1 test.c "$inputs/triton/tritonDxbc.c" -o "$out/dxbc_test"
"$out/dxbc_test"
cc -std=c11 -Wall -Wextra -iquote "$kmd" -fsanitize=address,undefined -O1 surface_test.c -o "$out/surface_test"
"$out/surface_test"
# Primaries of both sides against the rule of the miniport.
cc -std=c11 -Wall -iquote "$kmd" -fsanitize=address,undefined -O1 abi_test.c "$kmd/display.c" -o "$out/abi_test"
"$out/abi_test"
python3 -I faults.py "$out" "$inputs/src/src" ../driver.cpp "$mesa/src/freedreno/vulkan/tu_knl_win32.cc"
