#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare RAW exposure and wavelet denoise results with a reference CLI.

Uses NumPy and tifffile. All DNGs, profiles and settings are temporary.
"""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from raw_black_parity import check, raw_frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", required=True, type=Path)
    args = parser.parse_args()
    before = args.baseline.resolve(strict=True)
    after = args.candidate.resolve(strict=True)
    with TemporaryDirectory(prefix="steep-raw-denoise-") as tmp:
        root = Path(tmp)
        photo = root / "photo.dng"
        raw_frame(photo, "photo")
        for wb, border in ((0, 4), (1, 11)):
            results = set()
            for auto in ("false", "true"):
                for denoise in ("false", "true"):
                    body = (f"[RAW Bayer]\nMethod=fast\nBorder={border}\n"
                            f"[RAW Preprocess WB]\nMode={wb}\n"
                            f"[Exposure]\nAuto={auto}\nClip=0.01\n"
                            f"[Directional Pyramid Denoising]\nEnabled={denoise}\n"
                            "LMethod=SLI\nLuma=42\nLdetail=20\nChroma=25\n"
                            "CMethod=MAN\nC2Method=MANU\n")
                    label = f"WB={wb} border={border} auto={auto} denoise={denoise}"
                    digest = check(before, after, photo, root, label, body)
                    if digest in results:
                        raise RuntimeError(f"Control did not produce a distinct render for {label}")
                    results.add(digest)


if __name__ == "__main__":
    main()
