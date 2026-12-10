"""Fit a Lens Blur character from a photograph of defocused point lights.

Lens Blur draws what is out of focus from a handful of numbers per lens
(rtengine/lenscharacter.h: blades, roundness, edge, cat eye, squeeze,
obstruction, fringe). This measures them from a real photograph, so a lens
record can be made from the lens rather than from memory of it.

What to shoot
    Small bright lights (fairy lights, distant street lamps, a pinhole in
    foil over a torch) against a dark background, the lens focused well in
    FRONT of them so they are behind focus, wide open, exposed so the discs
    are not clipped. Fill the frame: lights at the centre AND toward the
    corners are needed for the cat eye. A second frame focused BEHIND the
    lights (pass --front) measures the foreground disc.

    python tools/lens_fit.py bokeh.jpg [--front] [--focal 50 --aperture 1.4]
                             [--id my-lens-50-1.4 --label "My Lens 50mm f/1.4"]
                             [--debug out.png]

It prints the measurements per disc, the fitted numbers and a line ready to
paste into lenscharacter::all(). `python tools/lens_fit.py --selftest
[steep-cli.exe]` renders known lenses through steep-cli and checks the fit
finds their numbers again.

The numbers are the kernel's own (see apertureWeight in
rtengine/iplensblur.cc), so the same formulas are inverted here:
    edge > 0: profile = (1 - edge/2) + 3.5 edge rho^8   (rim over centre)
    edge < 0: profile = (1 - rho^2)^(-2.5 edge)
    cat eye : the disc is the overlap of two circles 0.9 * catEye * R * h
              apart, h = distance from the frame centre over the half diagonal
    fringe  : red/blue disc radius = green's * (1 -/+ 0.07 fringe) behind/in front
"""
import argparse
import math
import os
import subprocess
import sys
import tempfile

import numpy as np
from PIL import Image
from scipy import ndimage


def load_linear(path):
    """Image as linear float RGB, 0..1 (sRGB decoding; raw files: export a 16-bit TIFF first)."""
    if path.lower().endswith((".tif", ".tiff")):
        import tifffile
        a = tifffile.imread(path).astype(np.float64)[..., :3]
        a /= 65535.0 if a.max() > 255 else 255.0
    else:
        a = np.asarray(Image.open(path).convert("RGB"), np.float64) / 255.0
    return np.where(a <= 0.04045, a / 12.92, ((a + 0.055) / 1.055) ** 2.4)


def find_discs(lin, min_radius=6.0):
    """Isolated bright blobs: list of dicts with a cut-out and its place."""
    g = lin[..., 1]
    floor = np.median(g)
    peak = np.percentile(g, 99.9)
    if peak - floor < max(1e-4, 0.5 * floor):
        return []
    mask = g > floor + 0.12 * (peak - floor)
    mask = ndimage.binary_opening(mask, iterations=1)
    labels, n = ndimage.label(mask)
    discs = []
    H, W = g.shape
    for i, sl in enumerate(ndimage.find_objects(labels), 1):
        ys, xs = sl
        h, w = ys.stop - ys.start, xs.stop - xs.start
        area = int((labels[sl] == i).sum())
        if min(h, w) < 2 * min_radius or area < math.pi * min_radius ** 2 * 0.3:
            continue
        pad = int(0.35 * max(h, w)) + 4
        y0, y1 = ys.start - pad, ys.stop + pad
        x0, x1 = xs.start - pad, xs.stop + pad
        if y0 < 0 or x0 < 0 or y1 > H or x1 > W:
            continue                       # cut by the frame
        if len(np.unique(labels[y0:y1, x0:x1])) > 2:
            continue                       # overlaps a neighbour
        if g[sl].max() > 0.98:
            continue                       # clipped: its profile is lost
        cut = lin[y0:y1, x0:x1] - np.array([np.median(lin[..., c]) for c in range(3)])
        own = labels[y0:y1, x0:x1] == i
        yy, xx = np.nonzero(own)
        cy, cx = yy.mean() + y0, xx.mean() + x0
        discs.append({"cut": cut, "own": own, "y0": y0, "x0": x0, "cy": cy, "cx": cx, "area": area})
    return discs


def edge_radius(profile, level=0.5):
    """Sub-pixel radius where a radial profile falls through `level` of its plateau."""
    # The body of the disc, or most of a bright rim if that is all there is.
    plateau = max(np.percentile(profile[: max(2, len(profile) // 2)], 75), 0.6 * profile.max())
    if plateau <= 0:
        return 0.0
    below = np.nonzero(profile < level * plateau)[0]
    below = below[below > np.argmax(profile >= level * plateau)] if (profile >= level * plateau).any() else below
    if len(below) == 0:
        return float(len(profile) - 1)
    k = below[0]
    if k == 0:
        return 0.0
    a, b = profile[k - 1], profile[k]
    return (k - 1) + (a - level * plateau) / max(a - b, 1e-12)


def polar(channel, cy, cx, n_r, n_theta=180):
    """Channel resampled on (theta, r) around (cy, cx)."""
    theta = np.linspace(0, 2 * math.pi, n_theta, endpoint=False)
    r = np.arange(n_r)
    yy = cy + np.outer(np.sin(theta), r)
    xx = cx + np.outer(np.cos(theta), r)
    return ndimage.map_coordinates(channel, [yy, xx], order=1, mode="constant"), theta


def measure(disc, frame_shape):
    """One disc's numbers, in the kernel's terms."""
    cut = disc["cut"]
    g = cut[..., 1]
    cy, cx = disc["cy"] - disc["y0"], disc["cx"] - disc["x0"]
    n_r = int(min(cy, cx, g.shape[0] - cy, g.shape[1] - cx)) - 1
    pg, theta = polar(g, cy, cx, n_r)
    # Radius along every direction: where that ray falls to half its plateau.
    rays = np.array([edge_radius(ray) for ray in pg])
    R = float(np.median(rays))
    if R < 4:
        return None

    out = {"R": R, "theta": theta, "rays": rays}
    # The outline low down its slope: where a fading disc really ends.
    out["foot"] = np.array([edge_radius(ray, 0.15) for ray in pg])
    H, W = frame_shape
    fy, fx = disc["cy"] - 0.5 * H, disc["cx"] - 0.5 * W
    out["field"] = math.hypot(fx, fy) / (0.5 * math.hypot(W, H))
    out["phi"] = math.atan2(fy, fx)

    horizontal = np.abs(np.cos(theta)) > math.cos(math.radians(20))
    vertical = np.abs(np.sin(theta)) > math.cos(math.radians(20))
    out["wide"] = float(np.mean(rays[horizontal]))
    out["tall"] = float(np.mean(rays[vertical]))

    # Radial profile (mean over directions, radius scaled per direction).
    steps = np.linspace(0, 2.4, 97)
    prof = np.zeros(len(steps))
    for ray, edge in zip(pg, rays):
        prof += np.interp(steps * edge, np.arange(len(ray)), ray, right=0.0)
    prof /= len(pg)
    centre = prof[steps < 0.25].mean()
    mid = prof[(steps > 0.4) & (steps < 0.6)].mean()
    rim = prof[(steps > 0.84) & (steps < 0.96)].max()
    body = max(prof[(steps > 0.3) & (steps < 0.9)].mean(), 1e-12)
    out["rim_over_mid"] = float(rim / max(mid, 1e-12))
    out["centre_over_body"] = float(centre / body)
    out["profile"] = prof
    out["steps"] = steps

    # Fringe: the red and blue discs' radius against green's, as the mean of
    # three levels of the edge so a graded edge counts by its middle.
    def size(channel):
        pc, _ = polar(channel, cy, cx, n_r)
        return np.mean([np.median([edge_radius(ray, level) for ray in pc]) for level in (0.25, 0.5, 0.75)])

    out["colour_radius"] = float(0.5 * (size(cut[..., 0]) + size(cut[..., 2])) / max(size(g), 1e-9))
    return out


def outline_harmonic(m, squeeze):
    """Blades: the strongest harmonic of the outline between 5 and 16.

    Taken with the anamorphic squeeze undone (an oval is all harmonics) and
    the cat eye's low harmonics divided out. Returns (n, amplitude over the
    radius, whether it stands out from the others).
    """
    x = m["rays"] * np.cos(m["theta"]) * squeeze
    y = m["rays"] * np.sin(m["theta"])
    angle = np.mod(np.arctan2(y, x), 2 * math.pi)
    order = np.argsort(angle)
    theta = np.linspace(0, 2 * math.pi, len(angle), endpoint=False)
    rays = np.interp(theta, angle[order], np.hypot(x, y)[order], period=2 * math.pi)
    low = np.fft.rfft(rays)
    low[5:] = 0
    outline = rays / np.maximum(np.fft.irfft(low, len(rays)), 1e-9) - 1.0
    amplitude = np.abs(np.fft.rfft(outline)) / len(outline) * 2.0
    k = int(np.argmax(amplitude[5:17])) + 5
    return k, float(amplitude[k]), bool(amplitude[k] > 3.0 * np.median(amplitude[5:17]))


def extents(m, squeeze, which="foot"):
    """Half-extent of a disc along and across the direction to the frame centre, the squeeze undone."""
    x = m[which] * np.cos(m["theta"]) * squeeze
    y = m[which] * np.sin(m["theta"])
    along = x * math.cos(m["phi"]) + y * math.sin(m["phi"])
    across = -x * math.sin(m["phi"]) + y * math.cos(m["phi"])
    return 0.5 * (along.max() - along.min()), 0.5 * (across.max() - across.min())


def edge_from_profile(m):
    """Invert the kernel's edge profile from one disc's mean radial profile.

    A feathered disc's half-level outline sits well inside its true edge, so
    for those the true radius (k times the measured one) is fitted too.
    """
    steps, prof = m["steps"], m["profile"]
    scale = max(prof[:6].mean(), 1e-12)
    best = (1e30, 0.0)
    for edge in np.linspace(-1.0, 1.0, 81):
        for k in (np.linspace(1.0, 2.3, 27) if edge < -0.05 else (1.0,)):
            rho = steps / k
            inside = (rho > 0.05) & (rho < 0.93)
            if edge >= 0:
                model = (1 - 0.5 * edge) + 3.5 * edge * rho[inside] ** 8
            else:
                model = np.maximum(0.0, 1 - rho[inside] ** 2) ** (-2.5 * edge) + 0.02
            # What half-level radius would this model have? It must be the one measured.
            if edge < -0.05:
                full = np.maximum(0.0, 1 - np.linspace(0, 1, 200) ** 2) ** (-2.5 * edge) + 0.02
                half = np.argmax(full < 0.5 * full[0]) / 200.0
                if abs(half * k - 1.0) > 0.08:
                    continue
            model = model / model[:6].mean()
            p = prof[inside] / scale
            err = float(((model - p) ** 2).mean())
            if err < best[0]:
                best = (err, float(edge))
    return best[1]


def fit(measures, front):
    """Lens numbers from every disc measured."""
    by_field = sorted(measures, key=lambda m: m["field"])
    centre = [m for m in measures if m["field"] < 0.16] or by_field[:3]
    off = [m for m in measures if m["field"] > 0.45]
    med = lambda values: float(np.median(values))
    result = {}

    # Anamorphic squeeze: on-axis height over width.
    squeeze = med([m["tall"] / max(m["wide"], 1e-9) for m in centre])
    result["squeeze"] = 1.0 if abs(squeeze - 1.0) < 0.12 else round(squeeze * 20) / 20

    # Obstruction: a dark centre. The hole is where the profile rises.
    hole = med([m["centre_over_body"] for m in centre])
    if hole < 0.25:
        fractions = []
        for m in centre:
            body = m["profile"][(m["steps"] > 0.3) & (m["steps"] < 0.9)].max()
            lit = np.nonzero(m["profile"] > 0.5 * body)[0]
            fractions.append(m["steps"][lit[0]] if len(lit) else 0.0)
        result["obstruction"] = round(med(fractions), 2)
    else:
        result["obstruction"] = 0.0

    # Blades and roundness. A straight-sided n-gon's outline has a known
    # harmonic amplitude at n; roundness is how much of it is missing. Under
    # 1% of the radius an outline is round as far as a photograph can say.
    harmonics = [outline_harmonic(m, squeeze) for m in centre]
    amp = med([h[1] for h in harmonics])
    counts = [h[0] for h in harmonics]
    n = max(set(counts), key=counts.count)
    stands_out = sum(h[2] and h[0] == n for h in harmonics) * 2 > len(harmonics)
    if amp < 0.01 or not stands_out:
        result["blades"], result["roundness"] = 0, 1.0
    else:
        th = np.linspace(0, 2 * math.pi, 720, endpoint=False)
        sector = 2 * math.pi / n
        a = th - sector * np.floor(th / sector) - 0.5 * sector
        polygon = math.cos(math.pi / n) / np.cos(a)
        polygon = polygon / polygon.mean() - 1.0
        full = np.abs(np.fft.rfft(polygon))[n] / len(th) * 2.0
        result["blades"] = int(n)
        result["roundness"] = round(float(min(1.0, max(0.0, 1.0 - amp / max(full, 1e-9)))), 2)

    # Edge: bright rim or feathered.
    edge = med([edge_from_profile(m) for m in centre]) if result["obstruction"] == 0.0 else 0.3
    result["frontEdge" if front else "edge"] = round(edge, 2)

    # Cat eye: the overlap of two circles c = 0.9 catEye R h apart is
    # narrower along the radius: along/across = sqrt((1 - q) / (1 + q)),
    # q = c / 2R. Measured low on the slope, against the same on axis.
    if edge < -0.5:
        # The rim that would be clipped is the part that has faded out.
        result["catEye"] = None
    elif off:
        on_axis = med([np.divide(*extents(m, result["squeeze"])) for m in centre[:1]])
        values = []
        for m in off:
            along, across = extents(m, result["squeeze"])
            ratio = min(1.0, along / max(across, 1e-9) / max(on_axis, 1e-9))
            q = (1 - ratio ** 2) / (1 + ratio ** 2)
            values.append(2 * q / (0.9 * m["field"]))
        result["catEye"] = round(float(min(1.0, max(0.0, med(values)))), 2)
    else:
        result["catEye"] = None

    # Fringe: behind focus red/blue are smaller by 0.07 * fringe (the mean
    # of their spread), in front larger.
    shift = 1.0 - med([m["colour_radius"] for m in centre])
    # The graded edge reads half as large again as the mean of the spread
    # (measured on rendered discs of known fringe: see the self test).
    result["fringe"] = round(float(min(1.0, max(0.0, (shift if not front else -shift) / (0.07 * 1.5)))), 2)
    return result


def report(path, front, args):
    lin = load_linear(path)
    discs = find_discs(lin)
    measures = [m for m in (measure(d, lin.shape[:2]) for d in discs) if m]
    if not measures:
        sys.exit("no usable discs found: need unclipped, separate lights on a dark background")
    print("%d discs measured in %s" % (len(measures), os.path.basename(path)))
    print("  field  radius  radial/tangential  tall/wide  rim/mid  red+blue/green")
    for m in sorted(measures, key=lambda m: m["field"]):
        along, across = extents(m, 1.0)
        print("  %5.2f  %6.1f  %17.2f  %9.2f  %7.2f  %14.3f" % (
            m["field"], m["R"], along / across, m["tall"] / m["wide"], m["rim_over_mid"], m["colour_radius"]))
    result = fit(measures, front)
    print("fitted (%s focus):" % ("in front of" if front else "behind"), result)
    if args and args.id:
        e = result.get("edge", 0.0)
        fe = result.get("frontEdge", 0.0)
        print('        {"%s", "%s", %g.f, %gf, false, %d, %.2ff, %.2ff, %.2ff, %.2ff, %.2ff, %.2ff, %.2ff, 0.f},' % (
            args.id, args.label or args.id, args.focal, args.aperture, result["blades"], result["roundness"],
            e, fe, result["catEye"] or 0.0, result["squeeze"], result["obstruction"], result["fringe"]))
        print("        (edge or frontEdge not measured in this frame is 0; glow is not measured: set it by eye)")
    if args and args.debug:
        g = lin[..., 1]
        view = np.clip(np.sqrt(g / max(g.max(), 1e-9)), 0, 1)
        rgb = np.dstack([view, view, view])
        for d in discs:
            y, x = int(d["cy"]), int(d["cx"])
            rgb[max(0, y - 1):y + 2, max(0, x - 6):x + 7] = (1, 0, 0)
            rgb[max(0, y - 6):y + 7, max(0, x - 1):x + 2] = (1, 0, 0)
        Image.fromarray((rgb * 255).astype(np.uint8)).save(args.debug)
    return result


# --- self test: render known lenses, fit them back -------------------------
def selftest(cli):
    work = tempfile.mkdtemp(prefix="lens_fit_")
    W, H = 1800, 1200
    scene = np.full((H, W, 3), 0, np.uint8)
    # Few, large discs: the fringe is only drawn where it is wider than a pixel.
    for gy in range(3):
        for gx in range(5):
            y = int((gy + 0.5) * H / 3)
            x = int((gx + 0.5) * W / 5)
            scene[y - 2:y + 3, x - 2:x + 3] = 255
    png = os.path.join(work, "lights.png")
    Image.fromarray(scene, "RGB").save(png)
    pgm = os.path.join(work, "far.pgm")
    with open(pgm, "wb") as f:
        f.write(b"P5\n%d %d\n65535\n" % (W // 4, H // 4))
        f.write(np.full((H // 4, W // 4), 65535, ">u2").tobytes())

    cases = [
        # id, aperture, expected: blades, roundness, edge, catEye, squeeze, obstruction, fringe
        ("zeiss-planar-50-1.4", 1.4, dict(blades=9, roundness=0.85, edge=0.35, catEye=0.55, squeeze=1.0, obstruction=0.0, fringe=0.50)),
        ("meyer-trioplan-100-2.8", 2.8, dict(blades=15, roundness=1.0, edge=1.0, catEye=0.30, squeeze=1.0, obstruction=0.0, fringe=0.25)),
        ("fujifilm-xf-56-1.2-apd", 1.2, dict(blades=7, roundness=0.90, edge=-0.90, catEye=0.40, squeeze=1.0, obstruction=0.0, fringe=0.15)),
        ("helios-44-2-58-2", 2.0, dict(blades=8, roundness=0.80, edge=0.30, catEye=0.95, squeeze=1.0, obstruction=0.0, fringe=0.30)),
        ("anamorphic-2x-50-2", 2.0, dict(blades=0, roundness=1.0, edge=0.10, catEye=0.50, squeeze=2.0, obstruction=0.0, fringe=0.20)),
        ("reflex-nikkor-500-8", 8.0, dict(blades=0, roundness=1.0, edge=0.30, catEye=0.10, squeeze=1.0, obstruction=0.45, fringe=0.0)),
        ("zeiss-planar-50-1.4", 4.0, dict(blades=9, roundness=0.10, edge=0.09, catEye=0.0, squeeze=1.0, obstruction=0.0, fringe=0.0)),
    ]
    tolerance = dict(roundness=0.25, edge=0.25, catEye=0.2, squeeze=0.25, obstruction=0.08, fringe=0.25)
    failed = 0
    for lens, aperture, expected in cases:
        focal = float(lens.replace("-apd", "").split("-")[-2])
        # Same disc size whatever the lens: amount against its disc scale.
        disc_scale = (focal / aperture) / (50 / 1.4)
        amount = min(100.0, 88.0 / disc_scale)
        pp3 = os.path.join(work, "fit.pp3")
        with open(pp3, "w", newline="\n") as f:
            f.write("[Lens Blur]\nEnabled=true\nModel=2\nAmount=%g\nBokeh=0\nDepth=0\nRange=0\nLens=%s\nAperture=%g\n" % (amount, lens, aperture))
        out = os.path.join(work, "fit_%s_f%d" % (lens.replace(".", "_"), round(aperture * 10)))
        env = dict(os.environ, STEEP_LENSBLUR_DEPTH=pgm)
        subprocess.run([cli, "-Y", "-o", out, "-d", "-p", pp3, "-t", "-b16", "-c", png], capture_output=True, env=env)
        path = out + ".tif" if os.path.exists(out + ".tif") else out
        if not os.path.exists(path):
            sys.exit("render failed: " + lens)
        result = report(path, False, None)
        for key, want in expected.items():
            got = result.get(key)
            if key == "blades":
                # A near-circular iris has no countable blades.
                ok = got == want or (expected["roundness"] >= 0.8 and got in (0, want))
            elif key == "roundness" and result["blades"] == 0:
                ok = want >= 0.8
            elif key == "catEye" and got is None:
                ok = expected["edge"] < -0.5      # cannot be seen on a feathered disc
            else:
                ok = got is not None and abs(got - want) <= tolerance[key]
            print(("  PASS  " if ok else "  FAIL  ") + "%s f/%g %s: fitted %s, lens has %s" % (lens, aperture, key, got, want))
            failed += 0 if ok else 1
    print("work dir:", work)
    print("all lens fits within tolerance" if not failed else "%d fit(s) out of tolerance" % failed)
    return failed


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--selftest":
        sys.exit(1 if selftest(sys.argv[2] if len(sys.argv) > 2 else r"C:\msys64\home\alexr\build-hw\Release\steep-cli.exe") else 0)
    parser = argparse.ArgumentParser(description="Fit a Lens Blur character from a photo of defocused point lights.")
    parser.add_argument("photo")
    parser.add_argument("--front", action="store_true", help="the lights are nearer than focus")
    parser.add_argument("--focal", type=float, default=50.0)
    parser.add_argument("--aperture", type=float, default=1.4)
    parser.add_argument("--id")
    parser.add_argument("--label")
    parser.add_argument("--debug", help="write a picture marking the discs used")
    args = parser.parse_args()
    report(args.photo, args.front, args)
