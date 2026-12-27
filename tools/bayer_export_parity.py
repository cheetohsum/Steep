#!/usr/bin/env python3
"""Compare Bayer DNG exports across orientation and color-filter layouts.

Requires numpy and tifffile. Uses isolated settings and generated sensor data.
"""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
import tifffile


def make_bayer(path, pattern, orientation, extra_tags=None, *, shape=(382, 546)):
    y, x = np.indices(shape)
    pixels = (23 * x + 71 * y + 521 * ((x // 13) ^ (y // 7))) % 16800
    tags = [
        (271, "s", 0, "Steep", False),
        (272, "s", 0, "Bayer fixture", False),
        (274, "H", 1, orientation, False),
        (33421, "H", 2, (2, 2), False),
        (33422, "B", 4, pattern, False),
        (50706, "B", 4, (1, 4, 0, 0), False),
        (50707, "B", 4, (1, 1, 0, 0), False),
        (50708, "s", 0, "Steep Bayer fixture", False),
        (50713, "H", 2, (2, 2), False),
        (50714, "H", 4, (32, 64, 78, 90), False),
        (50717, "I", 1, 16383, False),
        (50721, "2i", 9, (1, 1, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1, 0, 1, 0, 1, 1, 1), False),
        (50728, "2I", 3, (1, 2, 1, 1, 2, 3), False),
        (50778, "H", 1, 21, False),
    ]
    if extra_tags is not None:
        tags.extend(extra_tags(pixels.shape[1], pixels.shape[0]))
    tifffile.imwrite(path, pixels.astype("uint16"), photometric=32803, metadata=None, extratags=tags)


def render(cli, photo, profile, directory, *, threads=2, options=""):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    settings = directory / "settings"
    settings.mkdir(exist_ok=True, parents=True)
    (settings / "options").write_text("[File Browser]\nParseExtensions=dng;\nParseExtensionsEnabled=1;\n" + options)
    env.update(OMP_NUM_THREADS=str(threads), OMP_THREAD_LIMIT=str(threads), STEEP_RAW_THREADS=str(threads),
               RT_SETTINGS=str(settings), RT_CACHE=str(directory / "cache"))
    target = directory / "result.tif"
    if target.exists():
        target.unlink()
    result = subprocess.run([cli, "-Y", "-o", target, "-d", "-p", profile, "-t", "-b16", "-c", photo],
                            cwd=directory, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
    if result.returncode != 0 or not target.exists():
        raise RuntimeError(result.stdout.decode(errors="replace")[-1500:])
    with tifffile.TiffFile(target) as image:
        pixels = image.asarray()
        if pixels.dtype != np.uint16 or pixels.ndim != 3 or pixels.shape[2] != 3 or pixels.max() == pixels.min():
            raise RuntimeError("Missing 16-bit RGB output")
        profile = image.pages[0].tags.get(34675)
        return pixels, profile.value if profile else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    args = parser.parse_args()
    before, after = (p.resolve(strict=True) for p in (args.baseline, args.candidate))
    with TemporaryDirectory(prefix="steep-bayer-") as tmp:
        root = Path(tmp)
        patterns = [(0, 1, 1, 2), (1, 0, 2, 1), (1, 2, 0, 1), (2, 1, 1, 0)]
        for index, pattern in enumerate(patterns):
            for orientation in (1, 6, 8):
                label = f"pattern-{index}-orientation-{orientation}"
                photo = root / (label + ".dng")
                make_bayer(photo, pattern, orientation)
                profile = root / (label + ".pp3")
                profile.write_text("[RAW Bayer]\nMethod=amaze\n[Coarse Transformation]\n"
                                   f"HorizontalFlip={str(index % 2 == 1).lower()}\n"
                                   f"VerticalFlip={str(index >= 2).lower()}\n")
                a, icc_a = render(before, photo, profile, root / "before")
                b, icc_b = render(after, photo, profile, root / "after")
                if icc_a != icc_b or not np.array_equal(a, b):
                    raise RuntimeError(f"Changed pixels or color profile in {label}")
                if (b.shape[0] > b.shape[1]) != (orientation != 1):
                    raise RuntimeError(f"Unexpected orientation in {label}")
                print(f"PASS {label} {b.shape[1]} x {b.shape[0]}", flush=True)


if __name__ == "__main__":
    main()
