#!/usr/bin/env python3
"""Static & contract checks for the VMRP Retrom fork."""
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]


def main():
    fork = json.loads((ROOT / "retrom-fork.json").read_text(encoding="utf-8"))
    assert re.fullmatch(fork["releaseTagPattern"], "retrom-core-gffe01e9fc203-r1")
    assert re.fullmatch(fork["releaseTagPattern"], "retrom-core-gffe01e9fc203-r1-rc.1")
    assert not re.fullmatch(fork["releaseTagPattern"], "retrom-core-gffe01e9fc203-r0")
    assert not re.fullmatch(fork["releaseTagPattern"], "v1.0.0")

    host_c = (ROOT / "platform/retrom/retrom_host.c").read_text(encoding="utf-8")
    for fn in [
        "retrom_set_heap_kb",
        "retrom_init",
        "retrom_shutdown",
        "retrom_event",
        "retrom_timer_fire",
        "retrom_set_edit_text",
        "retrom_width",
        "retrom_height",
        "retrom_pixels",
        "retrom_frame_seq",
        "retrom_get_exit_requested",
        "retrom_get_fatal_error",
    ]:
        assert fn in host_c, f"missing exported symbol in retrom_host.c: {fn}"

    bridge_c = (ROOT / "bridge.c").read_text(encoding="utf-8")
    assert "Module.retromHost" in bridge_c
    assert "bridge_shutdown" in bridge_c
    assert "retrom_on_exit_requested" in bridge_c
    assert "retrom_on_fatal_error" in bridge_c

    build_web = (ROOT / ".github/rpg-runtime/build-web.sh").read_text(encoding="utf-8")
    assert "-s MODULARIZE=1" in build_web
    assert "-s EXPORT_ES6=1" in build_web
    assert "-DUNICORN_ARCH=arm" in build_web
    print("VMRP release contract test: ok")


if __name__ == "__main__":
    main()
