#!/usr/bin/env python3
"""Compare full-frame 16-bit X-Trans TIFFs, including borders, with a reference CLI.

Supply a Fujifilm X-Trans RAW. Use --baseline for bit-exact comparison with a
second build, or --compare-threads N to compare one worker against N workers.
Requires numpy and tifffile. All profiles and rendered files are temporary.
"""
import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

import numpy as np
import tifffile


def render(cli, photo, root, method, threads):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("RT_", "STEEP_"))}
    env.update(OMP_NUM_THREADS=str(threads), OMP_THREAD_LIMIT=str(threads), STEEP_RAW_THREADS="1",
               RT_SETTINGS=str(root / "settings"), RT_CACHE=str(root / "cache"))
    # A clean CLI install may have no enabled extensions until it loads
    # an options file. Give both builds identical, isolated RAW settings.
    settings = root / "settings"
    if not settings.exists():
        settings.mkdir()
        (settings / "options").write_text(
            "[File Browser]\nParseExtensions=raf;dng;\nParseExtensionsEnabled=1;1;\n"
        )
    profile, target = root / "method.pp3", root / "image.tif"
    profile.write_text(f"[RAW X-Trans]\nMethod={method}\n")
    if target.exists():
        target.unlink()
    result = subprocess.run([cli, "-Y", "-o", target, "-d", "-p", profile, "-t", "-b16", "-c", photo],
                            cwd=root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
    if result.returncode or not target.exists():
        raise RuntimeError(result.stdout.decode(errors="replace")[-1600:])
    with tifffile.TiffFile(target) as image:
        icc = image.pages[0].tags.get(34675)
        return image.asarray(out="memmap"), icc.value if icc else None


def check(method, baseline, candidate, photo, ref, test, threads):
    before, ref_icc = render(baseline, photo, ref, method, 1)
    after, new_icc = render(candidate, photo, test, method, threads)
    if before.shape != after.shape or before.dtype != np.uint16 or after.dtype != np.uint16:
        raise RuntimeError(f"{method} changed dimensions or sample type")
    if ref_icc != new_icc:
        raise RuntimeError(f"{method} changed the embedded color profile")
    for y in range(0, before.shape[0], 128):
        a, b = before[y:y + 128], after[y:y + 128]
        if not np.array_equal(a, b):
            row, col, channel = np.argwhere(a != b)[0]
            raise RuntimeError(f"{method} differs at ({col}, {y + row}), channel {channel}")
    print(f"PASS {method} {before.shape[1]} x {before.shape[0]}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("photo", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--baseline", type=Path)
    mode.add_argument("--compare-threads", type=int, metavar="N")
    args = parser.parse_args()
    if args.compare_threads is not None and args.compare_threads < 2:
        parser.error("--compare-threads requires at least two workers")
    cli, photo = (p.resolve(strict=True) for p in (args.candidate, args.photo))
    baseline = args.baseline.resolve(strict=True) if args.baseline else cli
    with TemporaryDirectory(prefix="steep-xtrans-") as tmp:
        ref, test = Path(tmp) / "reference", Path(tmp) / "candidate"
        ref.mkdir()
        test.mkdir()
        for method in ("3-pass (best)", "fast", "1-pass (medium)", "2-pass", "4-pass"):
            check(method, baseline, cli, photo, ref, test, args.compare_threads or 1)


if __name__ == "__main__":
    main()
