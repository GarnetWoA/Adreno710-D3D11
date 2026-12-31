#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.deps/inputs"
export LC_ALL=C
hash_tree() {
  (cd "$1" && find -L "${@:2}" -name .git -prune -o -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum)
}
up=src/virtio/neptune/triton
hash_tree dl/utmmesa/dev_neptune-next/$up include gen translate workaround
hash_tree dl/utmmesa/neptune/$up tritonDxbc.c
hash_tree dl/dxvk321/src include/spirv include/vulkan subprojects/dxbc-spirv subprojects/libdisplay-info
hash_tree probe/build/ov .
