#!/usr/bin/env python3
"""Fetch and patch pinned unicorn.js + unicorn sources into .retrom-build/unicorn.js."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / ".retrom-build"
UNICORN_JS_DIR = BUILD / "unicorn.js"
UNICORN_DIR = UNICORN_JS_DIR / "unicorn"

UNICORN_JS_REPO = "https://github.com/AlexAltea/unicorn.js.git"
UNICORN_JS_COMMIT = "1220477c7fb0f8fe4b500f4bd211de52f6dfe638"
UNICORN_REPO = "https://github.com/unicorn-engine/unicorn.git"
UNICORN_COMMIT = "8028ec436f2d9376525352dd38ed9ed6b9f6be10"
PATCH_MARKER = BUILD / ".unicorn-patched-commit"


def run(cmd, cwd=None):
    subprocess.run(cmd, cwd=cwd, check=True)


def git_head(repo: Path) -> str:
    if not (repo / ".git").exists():
        return ""
    res = subprocess.run(["git", "-C", str(repo), "rev-parse", "HEAD"], capture_output=True, text=True)
    return res.stdout.strip() if res.returncode == 0 else ""


def ensure_repo(target: Path, url: str, commit: str):
    if git_head(target) == commit:
        return
    if target.exists():
        shutil.rmtree(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    run(["git", "init", str(target)])
    run(["git", "-C", str(target), "remote", "add", "origin", url])
    run(["git", "-C", str(target), "fetch", "--depth", "1", "origin", commit])
    run(["git", "-C", str(target), "checkout", "--detach", commit])


def copytree(src: Path, dst: Path):
    dst.mkdir(parents=True, exist_ok=True)
    for item in sorted(src.iterdir()):
        target = dst / item.name
        if item.is_dir():
            copytree(item, target)
        elif not target.exists():
            shutil.copy2(item, target)


def apply_patch(repo: Path, patch: Path):
    check = subprocess.run(
        ["git", "-C", str(repo), "apply", "--reverse", "--check", str(patch)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if check.returncode == 0:
        return
    run(["git", "-C", str(repo), "apply", str(patch)])


def patch_tcg_temp_guard(unicorn_dir: Path):
    """Stop TB translation before 32-bit host TCG temp slots overflow TCG_MAX_TEMPS."""
    tcg_h = unicorn_dir / "qemu/include/tcg/tcg.h"
    text = tcg_h.read_text()
    guarded = "return tcg_ctx->nb_ops >= 4000 || tcg_ctx->nb_temps >= TCG_MAX_TEMPS - 256;"
    if guarded in text:
        return
    original = "return tcg_ctx->nb_ops >= 4000;"
    if original not in text:
        raise RuntimeError(f"Expected tcg_op_buf_full return statement not found in {tcg_h}")
    tcg_h.write_text(text.replace(original, guarded, 1))


def main():
    marker_val = f"{UNICORN_JS_COMMIT}:{UNICORN_COMMIT}:tcg-temp-guard-v1"
    if PATCH_MARKER.is_file() and PATCH_MARKER.read_text().strip() == marker_val and (UNICORN_DIR / "qemu/include/exec/helper-adapter.h").is_file():
        return

    ensure_repo(UNICORN_JS_DIR, UNICORN_JS_REPO, UNICORN_JS_COMMIT)
    ensure_repo(UNICORN_DIR, UNICORN_REPO, UNICORN_COMMIT)

    # Apply unicorn.js TCI & Emscripten helper adapter patches idempotently.
    copytree(UNICORN_JS_DIR / "externals/qemu-5.0.1", UNICORN_DIR / "qemu")
    apply_patch(UNICORN_DIR, UNICORN_JS_DIR / "src/patches/unicorn-tci.patch")
    adapter_dst = UNICORN_DIR / "qemu/include/exec/helper-adapter.h"
    if not adapter_dst.exists():
        shutil.copy2(UNICORN_JS_DIR / "src/qemu/helper-adapter.h", adapter_dst)
    apply_patch(UNICORN_DIR, UNICORN_JS_DIR / "src/patches/unicorn-adapters.patch")
    apply_patch(UNICORN_DIR, UNICORN_JS_DIR / "src/patches/unicorn-ppc-fix.patch")
    patch_tcg_temp_guard(UNICORN_DIR)
    run(["bash", "symbols.sh"], cwd=UNICORN_DIR)

    PATCH_MARKER.write_text(marker_val + "\n")
    print(f"Prepared patched Unicorn sources ({marker_val})")


if __name__ == "__main__":
    main()
