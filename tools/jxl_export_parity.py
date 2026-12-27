#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare JPEG XL imports from two Steep builds at float precision.

Both CLIs must recognize .jxl as non-RAW input and have libjxl support.
Requires cjxl, Pillow, NumPy and tifffile. No photos or settings are modified.
"""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
from PIL import Image, ImageCms
import tifffile


def fixtures(root, encoder):
    def encode(source, name, distance=0, *extra):
        target = root / (name + ".jxl")
        subprocess.run([encoder, source, target, "--num_threads=1", "--quiet",
                        "-e", "3", "-d", str(distance), *extra], check=True, timeout=90)
        return target

    # Odd dimensions and a long row exercise partial spans and padded planes.
    y, x = np.ogrid[:1057, :1921]
    rgb = np.stack(((x * 5 + y) % 256, (x ^ y) % 256, (x + 11 * y) % 256), axis=2).astype("uint8")
    picture = Image.fromarray(rgb)
    picture.save(root / "rgb.png")
    yield encode(root / "rgb.png", "lossy", 1.3, "--progressive")
    lossless = encode(root / "rgb.png", "lossless")
    yield lossless

    small = rgb[:197, :367]
    patch = Image.fromarray(small)
    icc = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
    patch.save(root / "profile.png", icc_profile=icc)
    yield encode(root / "profile.png", "profile")

    alpha = Image.fromarray(np.dstack((small, small[..., 0])))
    alpha.save(root / "rgba.png")
    yield encode(root / "rgba.png", "rgba")

    gray = small[..., 1].astype("uint16") * 256 + small[..., 2]
    Image.fromarray(gray).save(root / "gray.png")
    yield encode(root / "gray.png", "gray16")

    # Values on both sides of [0, 1] must retain the original scaling.
    with (root / "float.pfm").open("wb") as f:
        f.write(b"PF\n367 197\n-1.0\n")
        f.write((small.astype("<f4") / 192.0 - 0.05).astype("<f4").tobytes())
    yield encode(root / "float.pfm", "float")

    exif = Image.Exif()
    exif[274] = 6
    patch.save(root / "rotate.jpg", exif=exif)
    yield encode(root / "rotate.jpg", "rotate", 0, "--lossless_jpeg=1")

    patch.save(root / "animation.png", save_all=True, duration=100,
               append_images=[Image.fromarray(255 - small)])
    yield encode(root / "animation.png", "animation")


def render(cli, root, source, reject):
    settings = root / "settings"
    if not settings.exists():
        settings.mkdir(parents=True)
        (settings / "options").write_text(
            "[File Browser]\nParseExtensions=jxl;\nParseExtensionsEnabled=1;\n"
        )
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    env.update(OMP_NUM_THREADS="1", OMP_THREAD_LIMIT="1", STEEP_RAW_THREADS="1",
               RT_SETTINGS=str(settings), RT_CACHE=str(root / "cache"))
    target = root / (source.stem + ".tif")
    result = subprocess.run([cli, "-Y", "-o", target, "-d", "-t", "-b32", "-c", source],
                            cwd=root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=120)
    if reject:
        # Steep returns -2 for a load error. Child statuses are unsigned
        # 32-bit numbers on Windows and unsigned bytes on POSIX.
        if result.returncode not in (0xfffffffe, 254) or target.exists():
            raise RuntimeError(f"Expected clean rejection of {source.name}, got {result.returncode}")
        return result.returncode
    if result.returncode or not target.exists():
        raise RuntimeError(result.stdout.decode(errors="replace")[-1200:])
    with tifffile.TiffFile(target) as image:
        page = image.pages[0]
        pixels = page.asarray(maxworkers=1)
        if pixels.dtype != np.float32 or pixels.ndim != 3 or pixels.shape[2] != 3:
            raise RuntimeError(f"Unexpected sample format for {source.name}")
        if not np.isfinite(pixels).all() or np.ptp(pixels) == 0:
            raise RuntimeError(f"Invalid samples for {source.name}")
        tags = tuple((key, page.tags[key].value) for key in (274, 34675) if key in page.tags)
        return pixels.shape, tags, hashlib.sha256(pixels.tobytes()).hexdigest()


def check(root, encoder, baseline, candidate):
    def compare(source, reject=False):
        expected = render(baseline, root / "baseline", source, reject)
        actual = render(candidate, root / "candidate", source, reject)
        if expected != actual:
            raise RuntimeError(f"{source.name} changed samples, dimensions, metadata or status")
        print("PASS", source.name, "rejected" if reject else actual[0], flush=True)

    for source in fixtures(root, encoder):
        compare(source)
    # Exercise two failure paths, before and after the output setup.
    data = (root / "lossless.jxl").read_bytes()
    for name, length in (("header", 4), ("truncated", len(data) * 3 // 4)):
        source = root / (name + ".jxl")
        source.write_bytes(data[:length])
        compare(source, reject=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    parser.add_argument("--cjxl", default="cjxl")
    args = parser.parse_args()
    with TemporaryDirectory(prefix="steep-jxl-") as tmp:
        check(Path(tmp), args.cjxl, args.baseline.resolve(strict=True),
              args.candidate.resolve(strict=True))


if __name__ == "__main__":
    main()
