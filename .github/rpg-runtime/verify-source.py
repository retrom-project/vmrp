#!/usr/bin/env python3
"""Validate the immutable VMRP baseline and publication boundaries."""
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
VMRP_BASE = "ffe01e9fc203a830ad55b6b9636500e0fdc971b4"
UNICORN_JS_BASE = "1220477c7fb0f8fe4b500f4bd211de52f6dfe638"
UNICORN_BASE = "8028ec436f2d9376525352dd38ed9ed6b9f6be10"

def main():
    fork = json.loads((ROOT / "retrom-fork.json").read_text(encoding="utf-8"))
    assert fork["schemaVersion"] == 1
    assert fork["forkRepository"] == "https://github.com/retrom-project/vmrp"
    assert fork["defaultBranch"] == "retrom/gffe01e9fc203"
    assert fork["upstreamMirrorBranch"] == "master"
    assert fork["adapterAbi"] == "vmrp-host-v1"
    assert fork["upstreams"] == [
        {"role": "vmrp", "repository": "https://github.com/vmrp/vmrp", "refType": "COMMIT", "ref": VMRP_BASE, "commit": VMRP_BASE},
        {"role": "unicorn-js", "repository": "https://github.com/AlexAltea/unicorn.js", "refType": "COMMIT", "ref": UNICORN_JS_BASE, "commit": UNICORN_JS_BASE},
        {"role": "unicorn", "repository": "https://github.com/unicorn-engine/unicorn", "refType": "COMMIT", "ref": UNICORN_BASE, "commit": UNICORN_BASE},
    ]
    assert fork["releaseAssets"] == [
        "LICENSE",
        "THIRD_PARTY_NOTICES.md",
        "brwcore.mrp",
        "cfunction.ext",
        "flaengine.mrp",
        "gb12.uc2",
        "gb12v2.uc2",
        "gb16.uc2",
        "netpay.mrp",
        "rpg-runtime-release.json",
        "vmrp.mjs",
        "vmrp.wasm",
    ]
    for rel in [
        "LICENSE",
        "THIRD_PARTY_NOTICES.md",
        "wasm/dist/fs/cfunction.ext",
        "wasm/dist/fs/mythroad/system/gb12.uc2",
        "wasm/dist/fs/mythroad/system/gb12v2.uc2",
        "wasm/dist/fs/mythroad/system/gb16.uc2",
        "wasm/dist/fs/mythroad/plugins/netpay.mrp",
        "wasm/dist/fs/mythroad/plugins/flaengine.mrp",
        "wasm/dist/fs/mythroad/plugins/ose/brwcore.mrp",
    ]:
        assert (ROOT / rel).is_file(), f"missing required file: {rel}"
    subprocess.run(["git", "merge-base", "--is-ancestor", VMRP_BASE, "HEAD"], cwd=ROOT, check=True)
    print("VMRP fork source contract: ok")

if __name__ == "__main__":
    main()
