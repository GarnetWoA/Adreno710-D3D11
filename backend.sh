#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
p=$PWD/.deps/inputs
out=${GARNET_UMD_OUT:?set it to the directory of this build}
host=$PWD/.deps/host
export PATH="$(ls -d "$HOME"/.local/opt/llvm-mingw-20261215*/bin):$host/bin:$PATH" LD_LIBRARY_PATH="$host/lib/x86_64-linux-gnu"
export TMPDIR=$out
mkdir -p "$out/inc"
cp "${GARNET_MESA:-$PWD/.deps/mesa}"/src/freedreno/vulkan/{tu_umd,garnet_gpu_abi}.h "$out/inc/"
# DXVK is built once per set of inputs and hard-linked into each build directory. Its objects do not depend on the path.
ver=$({ cat inputs.sha256 {umd,meson,offscreen,runtime,alloc}.patch arm64.ini backend.sh "$out"/inc/*.h; sha256sum <"$host/bin/glslang"
  aarch64-w64-mingw32-clang --version; meson --version; ninja --version; } | sha256sum | cut -c1-16)
if [[ ${GARNET_CACHE:-0} == 1 ]]; then ver=$ver-cache; fi
c=$PWD/.deps/dxvk-cache/$ver
if [[ ! -e $c/SHA256SUMS ]]; then
  rm -rf "$c"
  mkdir -p -m700 "$c/src"
  repo=$p/dl/dxvk321/src
  GIT_NO_LAZY_FETCH=1 git -C "$repo" archive 83247ae03db742faee609d31619a86dcdbfe0a3e | tar -C "$c/src" -xf -
  tar -C "$repo" --exclude=.git -cf - include/spirv include/vulkan subprojects/dxbc-spirv subprojects/libdisplay-info | tar -C "$c/src" -xf -
  for change in umd meson offscreen runtime alloc; do
    patch --no-backup-if-mismatch -d "$c/src" -p1 < "$change.patch"
  done
  if [[ ${GARNET_CACHE:-0} == 1 ]]; then
    # Turnip owns persistence. DXVK reads translated shaders synchronously.
    f=$c/src/src/dxvk/dxvk_device.cpp
    sed -i '/if (env::getEnvVar("DXVK_SHADER_CACHE")/,+1d' "$f"
    ! grep -q 'm_shaderCache = DxvkShaderCache::getInstance' "$f" || exit 1
  fi
  cp -r "$out/inc" "$c/inc"
  meson setup "$c/dxvk" "$c/src" --cross-file "$PWD/arm64.ini" --wrap-mode=nodownload --buildtype release -Db_ndebug=if-release -Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false -Dcpp_args="['-DDXVK_BUILD_UMD','-I$c/inc']"
  cd "$c/dxvk"
  mapfile -t targets < <(ninja -t targets all | cut -d: -f1 | grep -E '^(src/(d3d11|dxgi)/.*\.obj|.*\.a)$' | grep -vE 'dll\.a$|version|dxgi_main|\.\._dxgi_')
  ninja -j8 "${targets[@]}"
  cd "$c"
  find src dxvk inc -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS.new
  mv SHA256SUMS.new SHA256SUMS
fi
cd "$c"
sha256sum -c --quiet SHA256SUMS || { echo "damaged cache: delete $c"; exit 1; }
cp -al src dxvk "$out/"
echo "DXVK $ver"
