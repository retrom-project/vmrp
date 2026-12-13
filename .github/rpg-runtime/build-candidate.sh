#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
output=${1:?absolute empty output directory required}
python3 "$root/.github/rpg-runtime/candidate_descriptor.py" prepare "$output"
python3 "$root/.github/rpg-runtime/verify-source.py"
python3 "$root/.github/rpg-runtime/prepare-unicorn.py"
mkdir -p "$root/.retrom-build/emscripten-cache"
docker run --rm --entrypoint bash \
  --user "$(id -u):$(id -g)" \
  --env HOME=/tmp \
  --env EM_CACHE=/source/.retrom-build/emscripten-cache \
  --volume "$root:/source" \
  --workdir /source \
  emscripten/emsdk@sha256:2491bc4bf6caf8c41993660822341bc72759cb577363dfe0781f0a2d05f7d357 \
  /source/.github/rpg-runtime/build-web.sh
cp \
  "$root/LICENSE" \
  "$root/THIRD_PARTY_NOTICES.md" \
  "$root/wasm/dist/fs/cfunction.ext" \
  "$root/wasm/dist/fs/mythroad/system/gb12.uc2" \
  "$root/wasm/dist/fs/mythroad/system/gb12v2.uc2" \
  "$root/wasm/dist/fs/mythroad/system/gb16.uc2" \
  "$root/wasm/dist/fs/mythroad/plugins/netpay.mrp" \
  "$root/wasm/dist/fs/mythroad/plugins/flaengine.mrp" \
  "$root/wasm/dist/fs/mythroad/plugins/ose/brwcore.mrp" \
  "$root/.retrom-build/web/vmrp.mjs" \
  "$root/.retrom-build/web/vmrp.wasm" \
  "$output/"
python3 "$root/.github/rpg-runtime/candidate_descriptor.py" finalize "$output" --core-id vmrp
