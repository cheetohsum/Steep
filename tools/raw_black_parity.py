#!/usr/bin/env python3
"""Check auto and manual RAW black levels, including dark/flat corrections.

Pass a candidate Steep CLI and --baseline path. Optional --xtrans compares a
real Fuji RAW too. Uses generated DNGs, isolated settings, NumPy and tifffile.
"""
import argparse
import hashlib
import struct
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np
import tifffile

from bayer_export_parity import make_bayer, render


def opcode_tags(width, height):
    # DNG opcodes use big endian regardless of the enclosing TIFF.
    # FixBadPixelsConstant in OpcodeList1, then one GainMap per Bayer plane in OpcodeList2.
    bad = struct.pack(">7I", 1, 4, 0x01030000, 0, 8, 0, 0)
    maps = bytearray(struct.pack(">I", 4))
    for top, left in ((0, 0), (0, 1), (1, 0), (1, 1)):
        table = struct.pack(">10I4dI4f", top, left, height, width, 0, 1, 2, 2, 2, 2,
                            1., 1., 0., 0., 1, 1.13 + top * 0.1, 1.2, 0.9, 1.3 + left * 0.1)
        maps += struct.pack(">4I", 9, 0x01030000, 0, len(table)) + table
    return [(51008, 7, len(bad), bad, False), (51009, 7, len(maps), bytes(maps), False)]


def raw_frame(path, kind):
    make_bayer(path, (0, 1, 1, 2), 1, opcode_tags if kind == "metadata" else None)
    pixels = tifffile.memmap(path)
    y, x = np.indices(pixels.shape)
    black = np.array([[32, 64], [78, 90]])[y % 2, x % 2]
    if kind == "dark":
        pixels[:] = black + 11 + (3 * x + y) % 13
    elif kind == "flat":
        pixels[:] = black + 5400 - (x - 273) ** 2 // 32 - (y - 191) ** 2 // 25
    else:
        # Force a visible, non-zero minimum for each color.
        pixels[:] = black + 378 + pixels % 12517
        if kind in ("zeros", "metadata"):
            pixels[::7, ::3] = 0
    pixels.flush()
    del pixels


def check(before, after, photo, root, name, body):
    profile = root / "levels.pp3"
    profile.write_text("[Version]\nVersion=352\n" + body, encoding="utf-8")
    signatures = []
    for cli, folder in ((before, "old"), (after, "new")):
        work = root / folder
        pixels, icc = render(cli, photo, profile, work)
        signatures.append((pixels.shape, hashlib.sha256(pixels).digest(), icc))
        del pixels
        (work / "result.tif").unlink()
    if signatures[0] != signatures[1]:
        raise RuntimeError(f"{name} changed 16-bit samples, dimensions or ICC data")
    print(f"PASS {name}", flush=True)
    return signatures[0][1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--xtrans", type=Path)
    args = parser.parse_args()
    before = args.baseline.resolve(strict=True)
    after = args.candidate.resolve(strict=True)
    with TemporaryDirectory(prefix="steep-raw-black-") as tmp:
        root = Path(tmp)
        files = {kind: root / f"{kind}.dng" for kind in ("photo", "zeros", "dark", "flat", "metadata")}
        for kind, path in files.items():
            raw_frame(path, kind)
        dark = f"DarkFrameAuto=false\nDarkFrame={files['dark'].as_posix()}\n"
        flat = f"FlatFieldAutoSelect=false\nFlatFieldFile={files['flat'].as_posix()}\n"
        results = set()
        for kind, calibration in (("plain", ""), ("dark", dark), ("flat", flat),
                                  ("both", dark + flat), ("zeros", ""),
                                  ("zero-repair", "FlatFieldFromMetaData=false\n"),
                                  ("gain-map", "FlatFieldFromMetaData=true\n")):
            if kind in ("zero-repair", "gain-map"):
                source = files["metadata"]
            else:
                source = files["zeros" if kind == "zeros" else "photo"]
            for mode in ("false", "true"):
                profile = ("[RAW]\n" + calibration +
                           "[RAW Bayer]\nMethod=fast\nPreBlack0=5\nPreBlack1=16\n"
                           f"PreBlack2=11\nPreBlack3=6\nDehablack={mode}\n"
                           f"[RAW X-Trans]\nDehablackx={'true' if mode == 'false' else 'false'}\n")
                sample = check(before, after, source, root, f"Bayer {kind} auto={mode}", profile)
                if sample in results:
                    raise RuntimeError(f"{kind} auto={mode} did not exercise a distinct edit")
                results.add(sample)
        if args.xtrans:
            source = args.xtrans.resolve(strict=True)
            results = set()
            for mode in ("false", "true"):
                profile = ("[RAW X-Trans]\nMethod=fast\nPreBlackRed=13\nPreBlackGreen=12\n"
                           f"PreBlackBlue=15\nDehablackx={mode}\n"
                           f"[RAW Bayer]\nDehablack={'true' if mode == 'false' else 'false'}\n")
                results.add(check(before, after, source, root, f"X-Trans auto={mode}", profile))
            if len(results) != 2:
                raise RuntimeError("X-Trans automatic and manual edits produced identical pixels")


if __name__ == "__main__":
    main()
