# Third-Party Notices

This WebAssembly core distribution bundles components from the following projects:

## 1. vmrp
- Upstream: https://github.com/vmrp/vmrp
- Commit: `ffe01e9fc203a830ad55b6b9636500e0fdc971b4`
- License: GNU General Public License v3.0 (see `LICENSE`)
- Included runtime assets from upstream `wasm/dist/fs/`: `cfunction.ext`, `mythroad/system/gb12.uc2`, `mythroad/system/gb16.uc2`, `mythroad/plugins/netpay.mrp`, `mythroad/plugins/flaengine.mrp`, `mythroad/plugins/ose/brwcore.mrp`.

## 2. unicorn.js (Emscripten / TCI patches for Unicorn)
- Upstream: https://github.com/AlexAltea/unicorn.js
- Commit: `1220477c7fb0f8fe4b500f4bd211de52f6dfe638`
- License: GPL-2.0 / MIT (per upstream repository)

## 3. Unicorn Engine (ARM target, QEMU TCG Interpreter)
- Upstream: https://github.com/unicorn-engine/unicorn
- Commit: `8028ec436f2d9376525352dd38ed9ed6b9f6be10`
- License: GNU General Public License v2.0 (see upstream repository)
