#!/usr/bin/env python3
"""Prepare Virtua Cop (1996 Windows PC) game files for PortMaster (BYOF).

Extracts data files from a Nero .nrg disc image (or an already-extracted CD folder),
rips all 18 Redbook CD-DA tracks (Track02.ogg..Track19.ogg) from Nero DAOX tables,
transcodes OPEN320.AVI (Indeo 4.1 -> Wine-native MS Video 1 RGB555), copies
NATIVE/DOC/MENUS_E.TXT -> MENUS.TXT, and generates VCOP.INI.

Requirements: Python 3.8+, ffmpeg on PATH (or --ffmpeg), 7z on PATH (or --7z for .nrg).
"""
import argparse
import os
import shutil
import struct
import subprocess
import tempfile


def extract_nrg_audio(nrg_path: str, music_dir: str, ffmpeg: str) -> int:
    os.makedirs(music_dir, exist_ok=True)
    with open(nrg_path, "rb") as f:
        f.seek(0, os.SEEK_END)
        fsize = f.tell()
        f.seek(fsize - 12)
        sig, hdr_off = struct.unpack(">4sQ", f.read(12))
        if sig != b"NER5":
            raise RuntimeError(f"Unsupported .nrg footer signature: {sig!r} (expected NER5)")
        f.seek(hdr_off)
        chunks = f.read(fsize - 12 - hdr_off)

        pos = 0
        tracks = []
        while pos + 8 <= len(chunks):
            cid = chunks[pos : pos + 4]
            clen = struct.unpack(">I", chunks[pos + 4 : pos + 8])[0]
            body = chunks[pos + 8 : pos + 8 + clen]
            if cid == b"DAOX":
                # 22-byte header followed by 42-byte track entries
                off = 22
                tnum = 1
                while off + 42 <= len(body):
                    mode = body[off + 16]
                    index1, end_off = struct.unpack(">QQ", body[off + 26 : off + 42])
                    if mode == 0x07 and end_off > index1:
                        tracks.append((tnum, index1, end_off))
                    tnum += 1
                    off += 42
                break
            if cid == b"END!":
                break
            pos += 8 + clen

        if not tracks:
            raise RuntimeError("No Redbook CD-DA tracks found in NER5/DAOX table.")

        for tnum, start_off, end_off in tracks:
            out_ogg = os.path.join(music_dir, f"Track{tnum:02d}.ogg")
            length = end_off - start_off
            print(f"Encoding Track{tnum:02d}.ogg ({length / (1024 * 1024):.1f} MB PCM)...")
            f.seek(start_off)
            proc = subprocess.Popen(
                [
                    ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                    "-f", "s16le", "-ar", "44100", "-ac", "2", "-i", "pipe:0",
                    "-c:a", "libvorbis", "-q:a", "4", out_ogg,
                ],
                stdin=subprocess.PIPE,
            )
            rem = length
            while rem > 0:
                buf = f.read(min(rem, 1024 * 1024))
                if not buf:
                    break
                proc.stdin.write(buf)
                rem -= len(buf)
            proc.stdin.close()
            if proc.wait() != 0:
                raise RuntimeError(f"ffmpeg failed while encoding Track{tnum:02d}.ogg")
    return len(tracks)


def copy_cd_files(cd_root: str, out_dir: str, ffmpeg: str) -> None:
    os.makedirs(out_dir, exist_ok=True)
    vcop_dir = os.path.join(cd_root, "NATIVE", "VCOP")
    comm_dir = os.path.join(cd_root, "COMMON")
    menus_src = os.path.join(cd_root, "NATIVE", "DOC", "MENUS_E.TXT")

    if not os.path.isfile(os.path.join(vcop_dir, "PPJDD.EXE")):
        raise RuntimeError(f"NATIVE/VCOP/PPJDD.EXE not found under {cd_root}")

    for fn in os.listdir(vcop_dir):
        src = os.path.join(vcop_dir, fn)
        if os.path.isfile(src):
            shutil.copy2(src, os.path.join(out_dir, fn))

    if os.path.isdir(comm_dir):
        for fn in os.listdir(comm_dir):
            src = os.path.join(comm_dir, fn)
            if not os.path.isfile(src):
                continue
            if fn.upper().endswith(".WAV"):
                shutil.copy2(src, os.path.join(out_dir, fn))
            elif fn.upper() == "OPEN320.AVI":
                print("Transcoding OPEN320.AVI (Indeo 4.1 -> Wine-native MS Video 1)...")
                subprocess.check_call(
                    [
                        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                        "-i", src, "-c:v", "msvideo1", "-pix_fmt", "rgb555le",
                        "-c:a", "copy", os.path.join(out_dir, "OPEN320.AVI"),
                    ]
                )

    if os.path.isfile(menus_src):
        shutil.copy2(menus_src, os.path.join(out_dir, "MENUS.TXT"))

    with open(os.path.join(out_dir, "VCOP.INI"), "wb") as f:
        f.write(b"[Language]\r\nCountry=ENGLISH\r\n\r\n[Install]\r\nMode=FULL\r\n")


def main() -> None:
    ap = argparse.ArgumentParser(description="Prepare Virtua Cop PC files for PortMaster.")
    src_grp = ap.add_mutually_exclusive_group(required=True)
    src_grp.add_argument("--nrg", help="Path to Virtua Cop 1.nrg Nero disc image")
    src_grp.add_argument("--cd-dir", help="Path to extracted Virtua Cop PC CD root folder")
    ap.add_argument("--out", required=True, help="Target virtuacop/gamedata directory")
    ap.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "ffmpeg", help="Path to ffmpeg")
    ap.add_argument("--7z", dest="sevenz", default=shutil.which("7z") or "7z", help="Path to 7z")
    args = ap.parse_args()

    if args.nrg:
        with tempfile.TemporaryDirectory(prefix="vcop_cd_") as tmp:
            print(f"Extracting ISO data track from {args.nrg}...")
            subprocess.check_call([args.sevenz, "x", "-y", f"-o{tmp}", args.nrg])
            copy_cd_files(tmp, args.out, args.ffmpeg)
        n = extract_nrg_audio(args.nrg, os.path.join(args.out, "Music"), args.ffmpeg)
        print(f"Done! Prepared game files + {n} OGG music tracks in {args.out}")
    else:
        copy_cd_files(args.cd_dir, args.out, args.ffmpeg)
        print(f"Done! Prepared game files in {args.out} (copy Track02.ogg..Track19.ogg into Music/).")


if __name__ == "__main__":
    main()
