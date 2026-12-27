#!/usr/bin/env python3
"""Compare current and legacy Film Negative TIFF exports with a previous Steep CLI.

Requires NumPy and tifffile. All inputs, settings and outputs are temporary.
"""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
import tifffile


def render(cli, directory, photo, pp3, depth, legacy, expect_medians):
    settings = directory / "settings"
    settings.mkdir(exist_ok=True, parents=True)
    (settings / "options").write_text(
        "[General]\nVerbose=true\n[File Browser]\nParseExtensions=tif;\nParseExtensionsEnabled=1;\n"
    )
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    env.update(RT_SETTINGS=str(settings), RT_CACHE=str(directory / "cache"),
               OMP_NUM_THREADS="1", OMP_THREAD_LIMIT="1", STEEP_RAW_THREADS="1")
    target = directory / (pp3.stem + ".tif")
    result = subprocess.run([cli, "-Y", "-d", "-p", pp3, "-o", target, "-t", f"-b{depth}", "-c", photo],
                            cwd=directory, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            timeout=120)
    trace = result.stdout.decode(errors="replace")
    if result.returncode or not target.exists():
        raise RuntimeError(trace[-1500:])
    if ("Channel medians: " in trace) != expect_medians:
        raise RuntimeError(f"Unexpected median calculation for {pp3.stem} in {cli}")
    if legacy and f"Upgraded from V{legacy} " not in trace:
        raise RuntimeError(f"Missing V{legacy} Film Negative conversion in {cli}\n{trace[-1500:]}")
    with tifffile.TiffFile(target) as tif:
        pixels = tif.asarray()
        tag = tif.pages[0].tags.get(34675)
        if (pixels.dtype != (np.uint16 if depth == 16 else np.float32)
                or not np.isfinite(pixels).all() or pixels.min() == pixels.max()):
            raise RuntimeError(f"Invalid TIFF output for {pp3.stem}")
        return pixels, tag.value if tag else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    args = parser.parse_args()
    old, new = (p.resolve(strict=True) for p in (args.baseline, args.candidate))
    with TemporaryDirectory(prefix="steep-negative-") as tmp:
        root = Path(tmp)
        # Exercise packed and padded rows, on either side of the histogram size cap.
        for width, height, depth in [(268, 207, 16), (539, 381, 32)]:
            y, x = np.indices((height, width))
            rgb = np.stack((x * 193, y * 287, x * 313 + y * 337), axis=2) % 57000 + 1000
            # A bright film holder makes an accidental change in the sampled area visible.
            rgb[(x < width // 5) | (x >= width - width // 5)
                | (y < height // 5) | (y >= height - height // 5)] = (63000, 64000, 65000)
            photo = root / f"negative-{width}.tif"
            tifffile.imwrite(photo, rgb.astype(np.uint16), photometric="rgb", metadata=None)
            input_space = "ColorSpace=0\nRefInput=0;0;0;\n"
            input_pp3 = root / f"{width}-reference.pp3"
            input_pp3.write_text(f"[Version]\nVersion=354\n[Film Negative]\nEnabled=true\n{input_space}")
            cases = [
                ("disabled", 354, 0, ""),
                ("input", 354, 0, input_space),
                ("working", 354, 0, "ColorSpace=1\nRefInput=0;0;0;\n"),
                ("legacy-full", 346, 1, ""),
                ("legacy-trimmed", 347, 2, "RedBase=0\nGreenBase=0\nBlueBase=0\n"),
                ("manual", 354, 0, "RefInput=12000;18000;17000;\nRefOutput=3000;3000;3000;\n"),
            ]
            for label, version, legacy, extra in cases:
                pp3 = root / f"{width}-{label}.pp3"
                enabled = "false" if label == "disabled" else "true"
                pp3.write_text(f"[Version]\nVersion={version}\n[Film Negative]\nEnabled={enabled}\n{extra}")
                expect_medians = label not in ("manual", "disabled")
                # Old non-RAW V1/V2 profiles used uninitialized white balance gains.
                # Use the baseline's current input-space conversion with identical
                # samples. V1 used the whole frame. Pad the baseline image so
                # its 20% border removal leaves exactly the original frame.
                reference_photo = photo
                if legacy == 1:
                    reference_photo = root / f"padded-{width}.tif"
                    dx, dy = width // 3, height // 3
                    padded = np.pad(rgb, ((dy, dy), (dx, dx), (0, 0)), mode="edge")
                    tifffile.imwrite(reference_photo, padded.astype(np.uint16), photometric="rgb", metadata=None)
                reference_pp3 = input_pp3 if legacy else pp3
                before, old_icc = render(old, root / "before" / label, reference_photo, reference_pp3,
                                         depth, 0, expect_medians)
                if legacy == 1:
                    before = before[dy:dy + height, dx:dx + width]
                after, new_icc = render(new, root / "after", photo, pp3, depth, legacy, expect_medians)
                if (before.shape != after.shape or after.shape != (height, width, 3)
                        or before.tobytes() != after.tobytes() or old_icc != new_icc):
                    raise RuntimeError(f"Changed dimensions, pixels or color profile for {pp3.stem}")
                if legacy:
                    repeat, icc = render(new, root / "repeat", photo, pp3, depth, legacy, expect_medians)
                    if repeat.tobytes() != after.tobytes() or icc != new_icc:
                        raise RuntimeError(f"Unstable legacy export for {pp3.stem}")
                if label == "disabled":
                    neutral = before.tobytes()
                elif before.tobytes() == neutral:
                    raise RuntimeError(f"Film Negative had no effect for {pp3.stem}")
                print(f"PASS {pp3.stem} {depth}-bit", flush=True)


if __name__ == "__main__":
    main()
