#!/usr/bin/env python3
"""Compare edited double-exposure partners in two Steep CLI builds.

Uses generated PNGs and isolated settings. Needs NumPy, Pillow and tifffile.
"""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
from PIL import Image
import tifffile


def make_fixture(root):
    base = root / "base.png"
    partner = root / "partner.png"
    Image.new("RGB", (353, 227), (40, 64, 90)).save(base)
    # Odd row widths exercise the scalar tail. A long edge over 2560
    # exercises the preview tier's early resize before RGB conversion.
    y, x = np.ogrid[:587, :2687]
    rgb = np.stack(((x + y) % 192, (x // 11 + y) % 180, (x + 7 * y) % 204), axis=-1)
    Image.fromarray(rgb.astype(np.uint8)).save(partner)
    profile = root / "double.pp3"
    profile.write_text(
        "[Double Exposure]\nEnabled=true\nAutoGain=false\nLayerCount=1\n"
        f"Layer1Path={partner.as_posix()}\nLayer1Enabled=true\nLayer1AsEdited=true\n"
        "Layer1Opacity=75\nLayer1BlendMode=1\nLayer1GateStrength=0\n",
        encoding="utf-8",
    )
    return base, partner, profile


def render(cli, root, base, profile, name, preview):
    settings = root / "settings"
    if not settings.exists():
        settings.mkdir(parents=True)
        (settings / "options").write_text("[File Browser]\nParseExtensions=png;\nParseExtensionsEnabled=1;\n")
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    env.update(OMP_NUM_THREADS="1", OMP_THREAD_LIMIT="1", STEEP_RAW_THREADS="1",
               RT_SETTINGS=str(settings), RT_CACHE=str(root / "cache"))
    if preview:
        env["STEEP_DE_PREVIEW_TIER"] = "1"
    target = root / (name + ".tif")
    result = subprocess.run([cli, "-Y", "-o", target, "-d", "-p", profile, "-t", "-b32", "-c", base],
                            cwd=root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=180)
    if result.returncode or not target.exists():
        raise RuntimeError(result.stdout.decode(errors="replace")[-1600:])
    with tifffile.TiffFile(target) as image:
        icc = image.pages[0].tags.get(34675)
        pixels = image.asarray()
        if pixels.shape != (227, 353, 3) or pixels.dtype != np.float32 or not np.isfinite(pixels).all():
            raise RuntimeError(f"{name} produced invalid float RGB data")
        return pixels.tobytes(), icc.value if icc else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline", type=Path, required=True)
    args = parser.parse_args()
    old, new = (p.resolve(strict=True) for p in (args.baseline, args.candidate))
    with TemporaryDirectory(prefix="steep-partner-") as tmp:
        root = Path(tmp)
        base, partner, profile = make_fixture(root)
        original = [p.read_bytes() for p in (base, partner, profile)]
        sidecar = partner.with_suffix(".png.pp3")
        edited = "[Exposure]\nCompensation=-0.8\n"
        crop = "[Crop]\nEnabled=true\nX=47\nY=13\nW=1821\nH=489\nFixedRatio=false\n"
        full = "[Crop]\nEnabled=true\nX=0\nY=0\nW=2687\nH=587\nFixedRatio=false\n"
        results = {}
        for name, params, preview in (
            ("unedited", None, False),
            ("edited", edited, False),
            ("full-rect", edited + full, False),
            ("offset-crop", edited + crop, False),
            ("neutral-bw", edited + "[Black & White]\nEnabled=true\n", False),
            ("preview", edited, True),
            ("preview-crop", edited + crop, True),
        ):
            if params is not None:
                sidecar.write_text(params)
            saved = sidecar.read_bytes() if sidecar.exists() else None
            expected = render(old, root / "old", base, profile, name, preview)
            actual = render(new, root / "new", base, profile, name, preview)
            if actual != expected:
                raise RuntimeError(f"{name} changed pixels or ICC data")
            if saved != (sidecar.read_bytes() if sidecar.exists() else None):
                raise RuntimeError(f"{name} changed the partner sidecar")
            results[name] = actual[0]
            print("PASS", name, flush=True)
        if results["edited"] != results["full-rect"]:
            raise RuntimeError("Explicit whole-image crop changed the composite")
        # Reject a false pass if both CLIs silently fell back to neutral decode.
        if len(set(results.values())) != len(results) - 1:
            raise RuntimeError("Expected distinct partner edits, crops and preview tiers")
        if original != [p.read_bytes() for p in (base, partner, profile)]:
            raise RuntimeError("Input file changed")


if __name__ == "__main__":
    main()
