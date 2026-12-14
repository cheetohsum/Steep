#!/usr/bin/env python3
"""Check staged Windows, AppImage and Steep.app files before uploading the package."""

import argparse
import filecmp
from pathlib import Path
import re
import subprocess


def check_bundle(bundle, source, windows_arch=None):
    mac = bundle.suffix == ".app"
    if windows_arch:
        bin_dir = data = libs = bundle
    elif mac:
        bin_dir = bundle / "Contents/MacOS"
        data = bundle / "Contents/Resources/share"
        libs = bundle / "Contents/Frameworks"
    else:
        bin_dir = data = bundle / "usr/bin"
        libs = bundle / "usr/lib"

    def require(path):
        if not path.is_file() or not path.stat().st_size or bundle not in path.resolve().parents:
            raise SystemExit(f"Missing, empty or external bundle file: {path}")

    if windows_arch:
        require(libs / "onnxruntime.dll")
        if windows_arch == "x86_64":
            require(libs / "DirectML.dll")

    # Use the exact versioned runtime names imported by the Unix binaries.
    # A build-host library can mask a missing file.
    for program in ("steep", "steep-cli"):
        executable = bin_dir / (program + ".exe" if windows_arch else program)
        require(executable)
        if windows_arch:
            continue
        tool = ["otool", "-L"] if mac else ["readelf", "-d"]
        deps = subprocess.check_output([*tool, executable], text=True)
        pattern = r"\blibonnxruntime(?:\.\d+)*\.dylib\b" if mac else r"\blibonnxruntime\.so(?:\.\d+)*\b"
        runtimes = set(re.findall(pattern, deps))
        if not runtimes:
            raise SystemExit(f"No ONNX Runtime dependency in {executable}")
        for runtime in runtimes:
            require(libs / runtime)
    if mac:
        require(libs / "libomp.dylib")

    # Compare the shared UI, presets and always-shipped models to this
    # checkout. Optional models acquired later are deliberately excluded.
    patterns = (
        "languages/default", "themes/common/steep-look.css", "themes/**/*.css",
        "icons/rawtherapee/index.theme", "icons/rawtherapee/scalable/apps/auto-grade-film.svg",
        "icons/rawtherapee/**/*.svg", "icons/rawtherapee/**/*.png",
        "fonts/jost/Jost-Variable.ttf", "fonts/michroma/Michroma-Regular.ttf",
        "profiles/Cinema/*.pp3", "profiles/Film Looks/*.pp3", "profiles/**/*.pp3",
        "models/aidenoise/ShadowWeightedL1.onnx", "models/ade20k_mobilenetv2_c1.onnx",
    )
    expected = set()
    for pattern in patterns:
        matches = list(source.glob(pattern))
        if not matches:
            raise SystemExit(f"No source assets for {pattern}")
        expected.update(matches)
    for original in sorted(expected):
        installed = data / original.relative_to(source)
        require(installed)
        if not filecmp.cmp(original, installed, shallow=False):
            raise SystemExit(f"Asset differs from checkout: {installed}")
    print(f"Verified {len(expected)} assets, both executables and runtime libraries in {bundle}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path, help="Windows install directory, AppDir or Steep.app")
    parser.add_argument("--windows", choices=("x86_64", "arm64"), help="Windows package architecture")
    args = parser.parse_args()
    check_bundle(args.bundle.resolve(), Path(__file__).resolve().parents[2] / "rtdata", args.windows)
