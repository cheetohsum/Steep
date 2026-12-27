#!/usr/bin/env python3
"""Compare motion and still double-exposure stacks in two Steep CLIs.

Uses generated files only. Requires NumPy, Pillow and tifffile.
"""

import argparse
from pathlib import Path
from tempfile import TemporaryDirectory

import numpy as np
from PIL import Image

from partner_export_parity import render


def write_image(path, height, width, shift):
    y, x = np.ogrid[:height, :width]
    rgb = np.stack(((x + y * 3 + shift) % 247, (2 * x + y) % 244, (7 * y - x) % 240), axis=-1)
    Image.fromarray(rgb.astype(np.uint8)).save(path)


def stack(path, layers, auto_gain=True):
    profile = [
        "[Double Exposure]", "Enabled=true", f"AutoGain={str(auto_gain).lower()}",
        "BaseEV=-0.2", "HighlightLatitude=27", f"LayerCount={len(layers)}",
    ]
    for i, (image, params) in enumerate(layers, 1):
        layer = dict(Path=image.as_posix(), Enabled="true", Opacity=78, BlendMode=0, GateStrength=0)
        layer.update(params)
        profile.extend(f"Layer{i}{k}={v}" for k, v in layer.items())
    path.write_text("\n".join(profile) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", type=Path, required=True)
    args = parser.parse_args()
    old, new = (p.resolve(strict=True) for p in (args.baseline, args.candidate))
    with TemporaryDirectory(prefix="steep-double-") as tmp:
        root = Path(tmp)
        base, a, b = (root / name for name in ("base.png", "one.png", "two.png"))
        write_image(base, 227, 353, 0)
        write_image(a, 121, 193, 31)
        write_image(b, 193, 111, 43)
        profile = root / "stack.pp3"
        still = dict(OffsetX=11, OffsetY=-12, Scale=64, EdgeFeather=47, Rotate=23)
        shutter = dict(MotionPath=2, MotionShutter=0.4, MotionSpeed=30, MotionNoise=20, MotionSeed=31)
        radial = dict(Pattern=3, PatternCount=5, PatternDiameter=62, PatternTwist=12, Scale=59, EdgeFeather=80)
        gate = dict(GateSource=1, GateLow=13, GateHigh=74, GateStrength=95, GateFeather=15)
        moving = dict(still, **shutter)
        mixed = [(a, moving), (b, dict(radial, BlendMode=6, **gate)), (b, dict(BlendMode=3, Softness=0.7))]
        results = {}
        for name, layers, meter, preview in [
            ("still", [(a, still)], True, False),
            ("unmetered", [(a, still)], False, False),
            ("radial", [(a, radial)], True, False),
            ("mirror", [(a, dict(Pattern=2, Scale=35, BlendMode=2, PatternStagger=42))], False, False),
            ("shutter", [(a, moving)], True, False),
            ("shutter-radial", [(a, dict(radial, **shutter))], True, False),
            ("gated", [(a, dict(still, **gate))], True, False),
            ("mixed", mixed, True, False),
            ("mixed-preview", mixed, True, True),
        ]:
            stack(profile, layers, meter)
            expected = render(old, root / "old", base, profile, name, preview)
            actual = render(new, root / "new", base, profile, name, preview)
            if actual != expected:
                raise RuntimeError(f"{name} changed pixel bytes or the embedded profile")
            if not preview and actual[0] in results.values():
                raise RuntimeError(f"{name} did not produce a distinct composite")
            results[name] = actual[0]
            print("PASS", name, flush=True)


if __name__ == "__main__":
    main()
