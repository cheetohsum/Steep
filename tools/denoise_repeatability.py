#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Require identical 16-bit DCT denoise exports across worker counts.

Optional --baseline reports differences against an older, non-repeatable
build. Allow only one 16-bit level of FFT rounding on active denoise and
require exact matches on disabled controls. This does not replace
the strict before/after test in denoise_export_parity.py.
"""
import argparse
from hashlib import sha256
from pathlib import Path
from tempfile import TemporaryDirectory
from time import perf_counter

import numpy as np

from bayer_export_parity import make_bayer, render
from raw_black_parity import raw_frame


def cases(root):
    small = root / "photo.dng"
    raw_frame(small, "photo")
    for wb, border in ((0, 4), (1, 11)):
        for auto in (False, True):
            for enabled in (False, True):
                yield small, wb, border, auto, enabled, "Lab", False

    # Force multiple tiles along each axis, including a narrower last column.
    large = root / "detail.dng"
    make_bayer(large, (0, 1, 1, 2), 1, shape=(1138, 1414))
    for method in ("Lab", "RGB"):
        yield large, 1, 5, False, True, method, True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--repeat", type=int, default=2)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    candidate = args.candidate.resolve(strict=True)
    baseline = args.baseline.resolve(strict=True) if args.baseline else None
    with TemporaryDirectory(prefix="steep-dct-") as tmp:
        root = Path(tmp)
        signatures = set()
        for photo, wb, border, auto, enabled, method, tiled in cases(root):
            label = f"wb={wb} auto={auto} denoise={enabled} {method} tiled={tiled}"
            profile = root / "denoise.pp3"
            profile.write_text(
                "[Version]\nVersion=352\n"
                f"[RAW Bayer]\nMethod=fast\nBorder={border}\n"
                f"[RAW Preprocess WB]\nMode={wb}\n"
                f"[Exposure]\nAuto={str(auto).lower()}\nClip=0.01\n"
                f"[Directional Pyramid Denoising]\nEnabled={str(enabled).lower()}\n"
                f"Method={method}\nLMethod=SLI\nLuma=42\nLdetail=20\nChroma=25\n"
                "CMethod=MAN\nC2Method=MANU\n", encoding="utf-8")
            limit = 4 if tiled else 0
            options = f"[Performance]\nRgbDenoiseThreadLimit={limit}\n"
            expected = None
            timings = []
            for _ in range(args.repeat):
                for threads in (1, 2, 4):
                    start = perf_counter()
                    pixels, icc = render(candidate, photo, profile, root / "new",
                                         threads=threads, options=options)
                    timings.append(round(1000 * (perf_counter() - start)))
                    if expected is None:
                        expected, expected_icc = pixels, icc
                    elif icc != expected_icc or not np.array_equal(pixels, expected):
                        raise RuntimeError(f"Unstable output with {threads} workers in {label}")

            digest = sha256(expected).hexdigest()
            if digest in signatures:
                raise RuntimeError(f"Control did not produce distinct pixels in {label}")
            signatures.add(digest)
            if baseline:
                old, old_icc = render(baseline, photo, profile, root / "old",
                                      threads=1, options=options)
                if old.shape != expected.shape or old_icc != expected_icc:
                    raise RuntimeError(f"Dimensions or color profile changed in {label}")
                diff = np.abs(old.astype(np.int32) - expected)
                print(f"BASELINE {label} max={diff.max()} changed={np.count_nonzero(diff)}/{diff.size}")
                if diff.max() > (1 if enabled else 0):
                    raise RuntimeError(f"Unexpected 16-bit difference in {label}")
            print(f"PASS {label} {digest[:12]} ms={timings}", flush=True)


if __name__ == "__main__":
    main()
