# VMRP Retrom Fork Guidelines

- **Fork identity**: `retrom-project/vmrp` is a formal GitHub fork of `vmrp/vmrp`. Keep `master` as the upstream mirror and land all Retrom changes on `retrom/gffe01e9fc203` via short-lived `feat/*`, `fix/*`, `build/*`, or `sync/upstream-*` branches.
- **Strict generality**: Never add per-game whitelists, title/filename/hash branching, or game-specific workarounds. All MRP loading, memory mapping, input, audio, dialog, and save behavior must derive generically from the Mythroad/MRP specification.
- **ABI & asset closure**: Keep `platform/retrom/retrom_host.c` and `.github/rpg-runtime/` aligned with `retrom-fork.json` (`vmrp-host-v1` and exact declared release assets).
- **Zero host pollution**: The WebAssembly module must be compiled with `MODULARIZE=1` and `EXPORT_ES6=1`, routing all host callbacks exclusively through `Module.retromHost` and never calling browser `alert()`, `confirm()`, `prompt()`, or C `exit()`.
- **Deterministic builds**: Build ARM-only Unicorn 2.x (`libunicorn.a`) and `vmrp.mjs`/`vmrp.wasm` from pinned upstream commits inside the pinned Emscripten container with `SOURCE_DATE_EPOCH=0` and `ZERO_AR_DATE=1`. Never rely on precompiled `.a` binaries from upstream.
- **No games in Git**: Never commit third-party `.mrp` games, test saves, or build caches (`.retrom-build/`).
