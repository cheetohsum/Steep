#!/usr/bin/env python3
"""Compare RAW preprocessing WB modes in two Steep CLI builds.

Inputs are generated with numpy and tifffile. A Fuji RAW is optional.
Each image comparison checks every 16-bit pixel, shape and embedded ICC data.
"""
import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

from raw_black_parity import check, raw_frame


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", type=Path, required=True)
    parser.add_argument("--xtrans", type=Path)
    args = parser.parse_args()
    old = args.baseline.resolve(strict=True)
    new = args.candidate.resolve(strict=True)
    with TemporaryDirectory(prefix="steep-wb-") as temp:
        root = Path(temp)
        for kind in ("photo", "zeros", "dark", "flat"):
            raw_frame(root / f"{kind}.dng", kind)
        corrections = ("[RAW]\nDarkFrameAuto=false\nFlatFieldAutoSelect=false\n"
                       f"DarkFrame={(root / 'dark.dng').as_posix()}\n"
                       f"FlatFieldFile={(root / 'flat.dng').as_posix()}\n")
        cases = [("Bayer", root / "photo.dng", ""),
                 ("Bayer zeros", root / "zeros.dng", ""),
                 ("Bayer dark and flat", root / "photo.dng", corrections)]
        if args.xtrans:
            cases.append(("X-Trans", args.xtrans.resolve(strict=True), ""))
        for name, source, options in cases:
            signatures = set()
            for mode, label in enumerate(("camera", "automatic")):
                pp3 = (options + f"[RAW Preprocess WB]\nMode={mode}\n"
                       "[RAW Bayer]\nMethod=fast\n[RAW X-Trans]\nMethod=fast\n")
                signatures.add(check(old, new, source, root, f"{name} {label} WB", pp3))
            if name == "Bayer" and len(signatures) != 2:
                raise RuntimeError("Generated Bayer fixture did not exercise different WB modes")


if __name__ == "__main__":
    main()
