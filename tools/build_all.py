#!/usr/bin/env python3
"""Cross-compile fbpresent.aarch64, 32-bit winmm.dll, and 32-bit dsound.dll using Zig 0.13.0."""
import argparse
import os
import shutil
import subprocess


def main() -> None:
    ap = argparse.ArgumentParser(description="Build Virtua Cop PortMaster native helpers with Zig.")
    ap.add_argument("--zig", default=shutil.which("zig") or "zig", help="Path to zig executable")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    fb_src = os.path.join(root, "src_pm", "fbpresent.c")
    fb_out = os.path.join(root, "port", "virtuacop", "tools", "fbpresent.aarch64")

    w_src = os.path.join(root, "src_winmm", "winmm.c")
    w_stubs = os.path.join(root, "src_winmm", "stubs.c")
    w_def = os.path.join(root, "src_winmm", "winmm.def")
    w_out = os.path.join(root, "port", "virtuacop", "gamedata", "winmm.dll")

    ds_src = os.path.join(root, "src_dsound", "dsound.c")
    ds_def = os.path.join(root, "src_dsound", "dsound.def")
    ds_out = os.path.join(root, "port", "virtuacop", "gamedata", "dsound.dll")

    print("Building fbpresent.aarch64 (aarch64-linux-gnu.2.17)...")
    subprocess.check_call(
        [
            args.zig, "cc", "-target", "aarch64-linux-gnu.2.17",
            "-O2", "-fno-sanitize=undefined", "-Wall", "-Wextra", "-s",
            fb_src, "-ldl", "-o", fb_out,
        ]
    )

    print("Building winmm.dll (x86-windows-gnu 32-bit PE)...")
    subprocess.check_call(
        [
            args.zig, "cc", "-target", "x86-windows-gnu",
            "-O2", "-fno-sanitize=undefined", "-shared", "-s",
            w_src, w_stubs, w_def, "-o", w_out,
        ]
    )

    print("Building dsound.dll (x86-windows-gnu 32-bit PE)...")
    subprocess.check_call(
        [
            args.zig, "cc", "-target", "x86-windows-gnu",
            "-O2", "-fno-sanitize=undefined", "-Wall", "-Wextra", "-shared", "-s",
            ds_src, ds_def, "-o", ds_out,
        ]
    )
    print(f"Built OK:\n  {fb_out}\n  {w_out}\n  {ds_out}")


if __name__ == "__main__":
    main()
