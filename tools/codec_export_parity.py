#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Headless codec parity checks using two installed Steep CLI builds.

Requires numpy, tifffile and Pillow. All inputs and outputs are temporary.
"""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
from PIL import Image
import tifffile


def render(cli, root, source, output, flags, reject=False):
    settings = root / "settings"
    if not settings.exists():
        settings.mkdir(parents=True)
        (settings / "options").write_text("[File Browser]\nParseExtensions=tif;\nParseExtensionsEnabled=1;\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    env.update(OMP_NUM_THREADS="1", OMP_THREAD_LIMIT="1", STEEP_RAW_THREADS="1",
               RT_SETTINGS=str(settings), RT_CACHE=str(root / "cache"))
    target = root / output
    result = subprocess.run([cli, "-Y", "-o", target, "-d", *flags, "-c", source],
                            cwd=root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=90)
    if reject:
        if not result.returncode or target.exists():
            raise RuntimeError("Incomplete TIFF was accepted")
        return result.returncode
    if result.returncode or not target.exists():
        raise RuntimeError(result.stdout.decode(errors="replace")[-1600:])
    return target


def payload(path):
    if path.suffix == ".tif":
        with tifffile.TiffFile(path) as image:
            page = image.pages[0]
            # Directory offsets and DEFLATE bitstreams may change. The strip
            # layout, predictors, profile, resolution and decoded samples may not.
            tags = tuple((key, page.tags[key].value) for key in
                         (258, 259, 262, 274, 277, 278, 282, 283, 284, 296, 317, 339, 34675)
                         if key in page.tags)
            if page.predictor == 3:
                # Float predictor decoding can require optional imagecodecs.
                # This fallback path must preserve the original compressed bytes.
                raw = path.read_bytes()
                pixels = tuple(raw[a:a + n] for a, n in zip(page.dataoffsets, page.databytecounts))
            else:
                pixels = page.asarray(maxworkers=1).tobytes()
            return page.shape, page.dtype, tags, pixels

    with Image.open(path) as im:
        decoded = im.mode, im.size, im.tobytes(), im.info.get("icc_profile")
    data = path.read_bytes()
    if path.suffix == ".png":
        # Pillow's RGB view drops the low byte of RGB16 samples.
        chunks = []
        i = 8
        while i + 12 <= len(data):
            size = int.from_bytes(data[i:i + 4], "big")
            if data[i + 4:i + 8] in (b"IHDR", b"IDAT"):
                chunks.append(data[i + 8:i + 8 + size])
            i += size + 12
        return decoded, chunks
    return decoded


def check(baseline, cli, root):
    rng = np.random.default_rng(24291)
    rgb = root / "rgb.tif"
    tifffile.imwrite(rgb, rng.integers(0, 65536, size=(229, 347, 3), dtype=np.uint16),
                     photometric="rgb", metadata=None, resolution=(173, 179))

    def compare(source, name, *flags, reject=False):
        old, new = [render(app, root / folder, source, name, flags, reject)
                    for app, folder in ((baseline, "reference"), (cli, "candidate"))]
        matches = old == new if reject else payload(old) == payload(new)
        if not matches:
            raise RuntimeError(f"Mismatch for {name}")
        print(f"PASS {name}", flush=True)

    for flags in ("-t", "-tz"):
        for depth in ("8", "16", "16f", "32"):
            compare(rgb, f"{flags[1:]}-{depth}.tif", flags, "-b" + depth)
    for depth in ("8", "16"):
        compare(rgb, f"png-{depth}.png", "-n", "-b" + depth)
    compare(rgb, "jpeg.jpg", "-j93")
    for channels in (1, 3, 4):
        for depth in (8, 16):
            for order, byteorder in (("le", "<"), ("be", ">")):
                prefix = f"input-{channels}-{depth}-{order}"
                source = root / (prefix + ".tif")
                shape = (193, 311) + (() if channels == 1 else (channels,))
                pixels = rng.integers(0, 1 << depth, size=shape, dtype=f"uint{depth}")
                tifffile.imwrite(source, pixels, photometric="minisblack" if channels == 1 else "rgb",
                                 compression="deflate", predictor=2, rowsperstrip=17, byteorder=byteorder,
                                 metadata=None)
                compare(source, prefix + ".tif", "-t", "-b16")

    for label, options in (
        ("single-row", dict(rowsperstrip=1, compression="deflate")),
        ("plain", dict(rowsperstrip=8)),
        ("big", dict(rowsperstrip=8, bigtiff=True, compression="deflate")),
    ):
        source = root / (label + ".tif")
        tifffile.imwrite(source, rng.integers(0, 65536, size=(173, 349, 4), dtype=np.uint16),
                         photometric="rgb", metadata=None, **options)
        compare(source, source.name, "-t", "-b16")

    source = root / "large-strip.tif"
    tifffile.imwrite(source, rng.integers(0, 65536, size=(241, 999, 3), dtype=np.uint16),
                     photometric="rgb", compression="deflate", predictor=2, rowsperstrip=241, metadata=None)
    compare(source, source.name, "-t", "-b16")

    # Keep the header but truncate the final strip on both the bounded
    # strip path and the oversized-strip scanline fallback.
    for original in (root / "input-3-16-le.tif", source):
        broken = root / ("incomplete-" + original.name)
        broken.write_bytes(original.read_bytes()[:-4096])
        compare(broken, broken.name, "-t", "-b16", reject=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="steep-codecs-") as tmp:
        check(args.baseline.resolve(strict=True), args.candidate.resolve(strict=True), Path(tmp))


if __name__ == "__main__":
    main()
