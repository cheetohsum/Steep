#!/usr/bin/env python3
"""Compare final preview pixels after a slider reversal, without starting GTK.

Run with two installed CLIs and a RAW, or use --depth with a model-equipped
candidate to compare the interactive field cache to full recomputation.
Use --stacked to exercise a burst with Film Lab and color grain enabled.
"""

import argparse
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def render(cli, photo, root, target, skip, steps, **options):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("STEEP_", "RT_"))}
    env.update(
        OMP_NUM_THREADS="1", OMP_THREAD_LIMIT="1", STEEP_RAW_THREADS="1",
        STEEP_PREVIEW_THREADS="1", STEEP_EDIT_TRACE="1",
        RT_SETTINGS=str(root / "settings"), RT_CACHE=str(root / "cache"),
        STEEP_CLI_EDIT_BENCH=str(photo), STEEP_CLI_EDIT_BENCH_TARGET=target,
        STEEP_CLI_EDIT_BENCH_SKIP=str(skip), STEEP_CLI_EDIT_BENCH_STEPS=str(steps),
        STEEP_CLI_EDIT_BENCH_OUT=str(root),
    )
    if target == "filmprint":
        profile = root / "film.pp3"
        profile.write_text("[Film Presets]\nEnabled=true\nModelVersion=6\nPreset=cinema_reveal_35\n")
        env["STEEP_CLI_EDIT_BENCH_PP3"] = str(profile)
    env.update(options)
    out = root / ("settled-" + target + ".ppm")
    if out.exists():
        out.unlink()
    result = subprocess.run([cli], cwd=root, env=env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=180)
    log = result.stdout.decode(errors="replace")
    if result.returncode or not out.exists():
        raise RuntimeError(f"{target} failed with {result.returncode}\n{log[-1500:]}")
    for line in log.splitlines():
        if "[cliEditBench]" in line and "p50=" in line:
            print(line, flush=True)
    pixels = out.read_bytes()
    if not pixels.startswith(b"P6\n") or len(pixels) <= 16:
        raise ValueError(f"Empty frame for {target}")
    return pixels, log


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("photo", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--baseline", type=Path)
    mode.add_argument("--depth", action="store_true")
    mode.add_argument("--stacked", action="store_true")
    parser.add_argument("--skip", type=int, default=4)
    args = parser.parse_args()
    if args.skip < 2:
        parser.error("Use a fit-view skip of at least 2")
    cli, photo = args.candidate.resolve(strict=True), args.photo.resolve(strict=True)
    with TemporaryDirectory(prefix="steep-edit-check-") as tmp:
        ref, test = Path(tmp) / "reference", Path(tmp) / "candidate"
        ref.mkdir()
        test.mkdir()
        if args.stacked:
            profile = ref / "film-grain.pp3"
            profile.write_text(
                "[Film Presets]\nEnabled=true\nModelVersion=6\nPreset=cinema_reveal_35\n"
                "[Grain]\nEnabled=true\nISO=400\nStrength=45\nScale=100\nColor=45\nStyle=0\n"
            )
            options = dict(STEEP_CLI_EDIT_BENCH_PP3=str(profile))
            reference, _ = render(cli, photo, ref, "exposure", args.skip, 6,
                                  STEEP_LIVE_SIZE_OVERVIEW="1", STEEP_LEGACY_SETTLE="1",
                                  STEEP_KEEP_GRAIN_TERMS="1", **options)
            pixels, trace = render(cli, photo, test, "exposure", args.skip, 24,
                                   STEEP_CLI_EDIT_BENCH_INTERVAL_MS="33", **options)
            if "lastInput=" not in trace or "settledPublished" not in trace or "grain size=" not in trace:
                raise RuntimeError("Missing burst timing, settlement or grain trace")
            if pixels != reference:
                raise RuntimeError("Burst capture differs from full recomputation")
            print("PASS stacked exposure burst and full-quality settlement", flush=True)
            reference, _ = render(cli, photo, ref, "grain", args.skip, 6, STEEP_LEGACY_EFFECTS="1",
                                  STEEP_LEGACY_SETTLE="1", **options)
            pixels, trace = render(cli, photo, test, "grain", args.skip, 6, **options)
            if pixels != reference:
                raise RuntimeError("Post-film replay differs from full recomputation")
            if "stage=detail-film-replay" not in trace:
                raise RuntimeError("Post-film replay not exercised. Use a smaller fit preview.")
            print("PASS grain over Film Lab and full recomputation", flush=True)
            return
        if args.depth:
            for amount in ("18", "33"):
                for control in ("bokeh", "cateye", "glow"):
                    options = dict(STEEP_CLI_LENS_CONTROL=control, STEEP_CLI_LENS_AMOUNT=amount)
                    before, _ = render(cli, photo, ref, "lensdepth", args.skip, 5,
                                       STEEP_FULL_LENS_PREVIEW="1", **options)
                    after, log = render(cli, photo, test, "lensdepth", args.skip, 5, **options)
                    hits = log.count("stage=lens-field-hit")
                    if before != after or "lens depth ready=1" not in log or not hits:
                        raise RuntimeError(f"{control} {amount}: pixels equal={before == after}, hits={hits}")
                    print(f"PASS {control} at {amount}, f/1.4, {hits} field hits", flush=True)
            return
        baseline = args.baseline.resolve(strict=True)
        for target in ("filmprint", "grain", "wb", "locallab", "locallab2", "exposure", "lensblur"):
            before, _ = render(baseline, photo, ref, target, args.skip, 8)
            after, _ = render(cli, photo, test, target, args.skip, 8)
            if before != after:
                raise RuntimeError(f"Settled frame changed for {target}")
            print(f"PASS {target}", flush=True)


if __name__ == "__main__":
    main()
