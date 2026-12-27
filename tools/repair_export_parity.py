#!/usr/bin/env python3
"""Check profiled AI repair against a previous Steep CLI with the same models.

Requires NumPy, tifffile and Pillow. Uses temporary generated images only.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
from PIL import ImageCms
import tifffile


def render(cli, root, image, profile, depth, version):
    settings = root / "settings"
    settings.mkdir(exist_ok=True, parents=True)
    (settings / "options").write_text("[File Browser]\nParseExtensions=tif;\nParseExtensionsEnabled=1;\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    env.update(RT_SETTINGS=str(settings), RT_CACHE=str(root / "cache"),
               OMP_NUM_THREADS="2", OMP_THREAD_LIMIT="2", STEEP_RAW_THREADS="1",
               STEEP_NO_SOURCE_MATCH="1", STEEP_EDIT_TRACE="1")
    target = root / "result.tif"
    if target.exists():
        target.unlink()
    result = subprocess.run([cli, "-Y", "-d", "-p", profile, "-o", target,
                             "-t", f"-b{depth}", "-c", image],
                            cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, timeout=300)
    trace = result.stdout.decode(errors="replace")
    if result.returncode or not target.exists():
        raise RuntimeError(trace[-1600:])
    if version:
        event = re.search(rf"\[aiPatch\] method=7 v={version} .*?model=([1-9]\d*) .*?ok=1 srgb=0", trace)
        if not event:
            raise RuntimeError(f"The test needs the profiled model path in {cli}\n{trace[-1600:]}")
        print(event.group(), flush=True)
    with tifffile.TiffFile(target) as tif:
        pixels = tif.asarray()
        tag = tif.pages[0].tags.get(34675)
        if (pixels.shape != (287, 391, 3) or not np.isfinite(pixels).all()
                or pixels.dtype != (np.uint16 if depth == 16 else np.float32)):
            raise RuntimeError("Unexpected repair result")
        return pixels.tobytes(), tag.value if tag else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    args = parser.parse_args()
    old = args.baseline.resolve(strict=True)
    new = args.candidate.resolve(strict=True)
    with TemporaryDirectory(prefix="steep-repair-icc-") as tmp:
        root = Path(tmp)
        image = root / "repair.tif"
        y, x = np.indices((287, 391))
        rgb = np.stack([x * 160, y * 220, (x * 77 + y * 81) % 57000], axis=2)
        rgb[(x - 191) ** 2 + (y - 140) ** 2 < 13 ** 2] = (61000, 700, 3421)
        icc = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
        tifffile.imwrite(image, rgb.astype(np.uint16), photometric="rgb",
                         metadata=None, iccprofile=icc)
        for depth, version in [(16, 2), (32, 4)]:
            profile = root / "spot.pp3"
            profile.write_text("[Version]\nVersion=353\n[Spot removal]\nEnabled=false\n")
            neutral = render(old, root / "old", image, profile, depth, 0)
            profile.write_text("[Version]\nVersion=353\n[Spot removal]\nEnabled=true\n"
                               f"Spot1=81;143;191;140;28;0.4;0.85;7;{version};0;0;\n"
                               "SpotStroke1=191;140;\n")
            before = render(old, root / "old", image, profile, depth, version)
            after = render(new, root / "new", image, profile, depth, version)
            if before[0] == neutral[0]:
                raise RuntimeError("The requested repair did not change the image")
            if before != after:
                raise RuntimeError(f"Repair v{version} changed pixels or output profile")
            print("PASS profiled repair", version, depth, flush=True)


if __name__ == "__main__":
    main()
