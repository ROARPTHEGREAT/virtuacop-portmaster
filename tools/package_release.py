#!/usr/bin/env python3
"""Package a clean BYOF PortMaster release zip (virtuacop.zip) with POSIX 0755 modes and strict LF."""
import argparse
import os
import zipfile

FORBIDDEN_EXTS = {".nrg", ".iso", ".bin", ".tex", ".bmp", ".wav", ".avi", ".ogg", ".exe", ".img"}
FORBIDDEN_NAMES = {"ppjdd.exe", "ddse.dll", "dpctrl.dll", "vcopus.dll", "menus.txt", "vcop.ini", "vcop.dat", "log.txt", "log.prev.txt", "screen.bmp"}
TEXT_EXTS = {".sh", ".gptk", ".conf", ".ini", ".json", ".xml", ".md", ".txt"}
EXEC_NAMES = {"Virtua Cop.sh", "play.sh", "fbpresent.aarch64", "box64"}


def add_file(zf: zipfile.ZipFile, full_path: str, arcname: str) -> None:
    base = os.path.basename(full_path)
    ext = os.path.splitext(base)[1].lower()
    if base.lower() in FORBIDDEN_NAMES or ext in FORBIDDEN_EXTS:
        raise RuntimeError(f"REFUSING to package copyrighted/runtime-generated file: {full_path}")

    data = open(full_path, "rb").read()
    if ext in TEXT_EXTS:
        data = data.replace(b"\r\n", b"\n")
        assert b"\r" not in data, f"CR found in {full_path}"

    zi = zipfile.ZipInfo(arcname.replace("\\", "/"))
    zi.compress_type = zipfile.ZIP_DEFLATED
    is_exec = base in EXEC_NAMES or base.endswith(".sh") or base.endswith(".aarch64")
    mode = 0o100755 if is_exec else 0o100644
    zi.external_attr = (mode & 0xFFFF) << 16
    zf.writestr(zi, data)


def main() -> None:
    ap = argparse.ArgumentParser(description="Build BYOF virtuacop.zip release archive.")
    ap.add_argument("--runtimes-dir", required=True, help="Directory containing box64/, wine.squashfs, runtimes/weston_pkg_0.2.squashfs")
    ap.add_argument("--out", required=True, help="Output path for virtuacop.zip")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    port_dir = os.path.join(root, "port")
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)

    count = 0
    with zipfile.ZipFile(args.out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        # 1. All BYOF port files from repo/port/
        for dirpath, _, files in os.walk(port_dir):
            for fn in sorted(files):
                full = os.path.join(dirpath, fn)
                rel = os.path.relpath(full, port_dir)
                add_file(zf, full, rel)
                count += 1

        # 2. Open-source ARM64 runtimes (box64, wine.squashfs, weston_pkg_0.2.squashfs)
        rt = args.runtimes_dir
        for rel_dir in ("box64", "runtimes"):
            sub = os.path.join(rt, rel_dir)
            if not os.path.isdir(sub):
                raise RuntimeError(f"Missing runtime dir: {sub}")
            for dirpath, _, files in os.walk(sub):
                for fn in sorted(files):
                    full = os.path.join(dirpath, fn)
                    rel = os.path.join("virtuacop", os.path.relpath(full, rt))
                    add_file(zf, full, rel)
                    count += 1

        wine_sq = os.path.join(rt, "wine.squashfs")
        if not os.path.isfile(wine_sq):
            raise RuntimeError(f"Missing {wine_sq}")
        add_file(zf, wine_sq, "virtuacop/wine.squashfs")
        count += 1

    sz_mb = os.path.getsize(args.out) / (1024 * 1024)
    print(f"Packaged {args.out}: {count} files, {sz_mb:.1f} MB (BYOF verified!)")


if __name__ == "__main__":
    main()
