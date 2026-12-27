"""Lens Blur depth-model verification probe.

Renders synthetic scenes through steep-cli with a depth map of known
distances (STEEP_LENSBLUR_DEPTH, see rtengine/iplensblur.cc) and checks what
the depth model promises:

  1. disc radius grows linearly with the difference in inverse distance;
  2. what is in focus keeps its exact pixels;
  3. a sharp subject does not bleed into the blurred background behind it;
  4. a blurred foreground spreads over the sharp background;
  5. each lens character draws its signature disc;
  6. a pp3 written before the Model key renders as the old binary did;
  7. a coarse, misplaced depth edge is put back on the picture's edge;
  8. the blur is applied to scene light, before exposure and the curves;
  9. colour fringe is a graded tint, not a hard ring;
 10. a tilted focus plane blurs by distance from a line, with no depth map;
 11. focus glow lays a halo around a light in focus and keeps its energy.
 12. noisy depth ramps do not leave sharp flecks in defocused silhouettes.
 13. near and far rail edges stay smooth while focused wires remain sharp.
 14. fine details crossing defocused surfaces do not become a sharp third layer.
 15. changes in depth slope and background brightness do not leave thin lines or colour fringes.
 16. a blurred background keeps the photo's own noise, and a clean one stays clean.
 17. stopping down deepens what is in focus.

Run after ANY change to rtengine/iplensblur.cc, rtengine/lenscharacter.h or
the pp3 load/save of [Lens Blur].

    python tools/lensblur_probe.py [path to steep-cli.exe] [old steep-cli.exe]
"""
import math
import os
import subprocess
import sys
import tempfile

import numpy as np
import tifffile
from PIL import Image

CLI = sys.argv[1] if len(sys.argv) > 1 else r"C:\msys64\home\alexr\build-hw\Release\steep-cli.exe"
OLD_CLI = sys.argv[2] if len(sys.argv) > 2 else None
WORK = tempfile.mkdtemp(prefix="lensblur_probe_")

W, H = 720, 360
DIAGONAL = math.hypot(W, H)
MAX_RADIUS = 0.045 * DIAGONAL       # lenscharacter::kMaxRadiusOverDiagonal, Amount 100
BG = 40
failures = []


def check(name, ok, detail=""):
    print(("PASS  " if ok else "FAIL  ") + name + ("   " + detail if detail else ""))
    if not ok:
        failures.append(name)


def write_png(name, array):
    path = os.path.join(WORK, name)
    Image.fromarray(array.astype(np.uint8), "RGB").save(path)
    return path


def write_pgm(name, depth01):
    path = os.path.join(WORK, name)
    data = np.clip(np.round(depth01 * 65535.0), 0, 65535).astype(">u2")
    with open(path, "wb") as f:
        f.write(b"P5\n%d %d\n65535\n" % (data.shape[1], data.shape[0]))
        f.write(data.tobytes())
    return path


def write_pp3(name, body):
    path = os.path.join(WORK, name)
    with open(path, "w", newline="\n") as f:
        f.write(body)
    return path


def blur_pp3(name, amount=50, lens="", depth=0, rng=0, bokeh=0, aperture=1.4, extra="", shape="circle"):
    return write_pp3(name, (
        "[Lens Blur]\nEnabled=true\nModel=2\nAmount=%g\nShape=%s\nCatEye=0\nBokeh=%g\n"
        "Depth=%d\nRange=%d\nLens=%s\nAperture=%g\nFocusX=-1\nFocusY=-1\n%s"
        % (amount, shape, bokeh, depth, rng, lens, aperture, extra)))


def render(pp3, image, out, depth=None, cli=None, far=None, refine=True, preview=False, noise=False):
    # Explicit extension keeps decimal apertures (e.g. dof1.4_30) in
    # the stem when the CLI replaces a supplied output extension.
    outp = os.path.join(WORK, out + ".tif")
    for candidate in (outp, outp + ".tif"):
        if os.path.exists(candidate):
            os.remove(candidate)
    env = dict(os.environ)
    env.pop("STEEP_LENSBLUR_PROBE_PREVIEW", None)
    if preview:
        env["STEEP_LENSBLUR_PROBE_PREVIEW"] = "1"
    env.pop("STEEP_LENSBLUR_DEPTH", None)
    env.pop("STEEP_LENSBLUR_FAR", None)
    if depth:
        env["STEEP_LENSBLUR_DEPTH"] = depth
    if far is not None:
        env["STEEP_LENSBLUR_FAR"] = str(far)
    env.pop("STEEP_LENSBLUR_NO_REFINE", None)
    if not refine:
        env["STEEP_LENSBLUR_NO_REFINE"] = "1"
    # The other checks look for specks and lines: kept noise would hide them.
    env.pop("STEEP_LENSBLUR_NO_NOISE", None)
    if not noise:
        env["STEEP_LENSBLUR_NO_NOISE"] = "1"
    r = subprocess.run([cli or CLI, "-Y", "-o", outp, "-d", "-p", pp3, "-t", "-b16", "-c", image],
                       capture_output=True, text=True, env=env)
    path = outp + ".tif" if os.path.exists(outp + ".tif") else outp
    if r.returncode or not os.path.exists(path):
        print(r.stdout[-2000:])
        print(r.stderr[-2000:])
        sys.exit("render failed: " + out)
    return tifffile.imread(path).astype(np.float64)[..., :3]


def linear(img16):
    v = img16 / 65535.0
    return np.where(v <= 0.04045, v / 12.92, ((v + 0.055) / 1.055) ** 2.4)


def half_width(profile, floor):
    """Half the width of the stretch above half of the profile's peak."""
    peak = profile.max()
    above = np.nonzero(profile > floor + 0.5 * (peak - floor))[0]
    return 0.5 * (above[-1] - above[0] + 1) if len(above) else 0.0


OFF = write_pp3("off.pp3", "[Lens Blur]\nEnabled=false\n")

# --- 1, 2: three lights at three distances; focus on the nearest ----------
scene = np.full((H, W, 3), BG, np.float64)
depth = np.zeros((H, W))
centres = [W // 6, W // 2, 5 * W // 6]
for i, cx in enumerate(centres):
    scene[H // 2 - 4:H // 2 + 5, cx - 4:cx + 5] = 255
depth[:, W // 3:2 * W // 3] = 0.5
depth[:, 2 * W // 3:] = 1.0
lights_png = write_png("lights.png", scene)
lights_pgm = write_pgm("lights.pgm", depth)

plain = render(OFF, lights_png, "lights_off")
blurred = render(blur_pp3("lights.pp3", amount=50), lights_png, "lights_on", lights_pgm)
lin = linear(blurred)[..., 1]
floor = linear(plain)[..., 1][8, 8]
radii = []
for cx in centres:
    lo, hi = cx - W // 6 + 6, cx + W // 6 - 6
    radii.append(half_width(lin[H // 2, lo:hi], floor))
expected_far = 0.5 * MAX_RADIUS
check("disc radius at infinity is Amount x 4.5% of the diagonal",
      abs(radii[2] - expected_far) < 0.2 * expected_far, "%.1f px, expected %.1f" % (radii[2], expected_far))
check("disc radius is linear in inverse distance",
      abs(radii[2] / max(radii[1], 1e-6) - 2.0) < 0.3, "far/mid = %.2f" % (radii[2] / max(radii[1], 1e-6)))
check("the light in focus is not blurred", radii[0] < 6.0, "%.1f px" % radii[0])
region = (slice(None), slice(0, W // 3 - 4))
check("in-focus pixels are bit-identical to the unblurred render",
      np.array_equal(plain[region], blurred[region]))
energy_plain = linear(plain)[:, 2 * W // 3 + 4:].sum()
energy_blur = linear(blurred)[:, 2 * W // 3 + 4:].sum()
check("blurring keeps the light's energy", abs(energy_blur / energy_plain - 1.0) < 0.03,
      "ratio %.4f" % (energy_blur / energy_plain))

# --- 3: sharp bright subject, blurred dark background ----------------------
scene = np.full((H, W, 3), BG, np.float64)
scene[:, :W // 2] = 230
depth = np.zeros((H, W))
depth[:, W // 2:] = 1.0
edge_png = write_png("edge.png", scene)
edge_pgm = write_pgm("edge.pgm", depth)
plain = render(OFF, edge_png, "edge_off")
blurred = render(blur_pp3("edge_back.pp3", amount=60), edge_png, "edge_back", edge_pgm)
row_plain = plain[H // 2, :, 1]
row = blurred[H // 2, :, 1]
dark = row_plain[W - 20]
bright = row_plain[20]
check("a sharp subject does not bleed into the blurred background",
      abs(row[W // 2 + 6] - dark) < 0.02 * (bright - dark),
      "6 px behind the edge: %.0f, background %.0f, subject %.0f" % (row[W // 2 + 6], dark, bright))
check("the subject's edge stays sharp", row[W // 2 - 3] == row_plain[W // 2 - 3])

# --- 4: blurred bright foreground over a sharp dark background -------------
depth = np.ones((H, W))
depth[:, :W // 2] = 0.0
fore_pgm = write_pgm("fore.pgm", depth)
blurred = render(blur_pp3("edge_front.pp3", amount=60, depth=100), edge_png, "edge_front", fore_pgm)
row = blurred[H // 2, :, 1]
reach = 0.6 * MAX_RADIUS
check("a blurred foreground spreads over the sharp background",
      row[W // 2 + 6] - dark > 0.15 * (bright - dark),
      "6 px past the edge: %.0f over a background of %.0f" % (row[W // 2 + 6], dark))
check("...and thins out inside its own edge", row[W // 2 - 6] < bright - 0.15 * (bright - dark),
      "%.0f of %.0f" % (row[W // 2 - 6], bright))
# For a straight step and a circular pupil the linear edge profile is
# continuous, with maximum slope 2/(pi*r). Allow for coarse-grid sampling.
strip = linear(blurred)[H//2, :, 1]
span = strip[20] - strip[-20]
jump = np.max(np.abs(np.diff(strip[W//2-8:W//2+8]))) / span
check("no hard seam at a defocused silhouette", jump < 1.2 / reach,
      "largest one-pixel step %.4f of the linear-light edge" % jump)
both = render(blur_pp3("edge_both.pp3", amount=100, depth=75), edge_png, "edge_both", fore_pgm)
profile = linear(both)[H//2, :, 1]
slope = np.diff(profile[W//2-20:W//2+21]) / (profile[20] - profile[-20])
check("two blurred depths meet without a second silhouette",
      -slope.min() < 1.2 / (.75 * MAX_RADIUS) and slope.max() < .002,
      "largest step %.4f" % -slope.min())
far_side = int(W // 2 + reach + 12)
check("...and stops where its disc ends", abs(row[far_side] - dark) < 0.01 * (bright - dark) + 2,
      "%.0f vs %.0f at +%d px" % (row[far_side], dark, far_side - W // 2))

# --- 4a: compare with an analytic thin lens, not just a smooth edge ---------
# For a flat occluder against constant radiance, visibility is the area of
# the pupil cut by a chord. A narrow bar is the difference of two such areas.
def pupil_coverage(x, radius):
    t = np.clip(x / radius, -1., 1.)
    return .5 + (np.arcsin(t) + t * np.sqrt(1. - t*t)) / np.pi


def pupil_test(name, focus, near, far, limit, width=0, cells=1, ramp=0, preview=False,
               dark_subject=False, boost=0):
    h, w = (512, 800) if preview else (H, W)
    radius = .045 * math.hypot(w, h) * abs(focus / 100. - near)
    x = np.arange(w) + .5 - w//2
    z = (np.arange(w//cells) + .5) * cells - w//2
    silhouette = x < 0
    foreground = z < 0
    expected = pupil_coverage(-x, radius)
    if width:
        silhouette &= x >= -width
        foreground &= z >= -width
        expected -= pupil_coverage(-x-width, radius)
    image = np.full((h, w, 3), 230 if dark_subject else BG, dtype=np.uint8)
    image[:, silhouette] = BG if dark_subject else 230
    fraction = np.clip(.5 + z/ramp, 0., 1.) if ramp else (~foreground).astype(float)
    depths = np.tile(near + (far-near)*fraction, (h//cells, 1))
    pp = blur_pp3(name+".pp3", amount=100, depth=focus, bokeh=boost)
    result = render(pp, write_png(name+".png", image), name+"_on",
                    write_pgm(name+".pgm", depths), preview=preview)
    profile = linear(result[h//2, :, 1])
    lo, hi = linear(np.array([dark, bright]))
    measured = (profile - lo) / (hi - lo)
    if dark_subject:
        measured = 1. - measured
    error = np.max(np.abs(measured - expected))
    jump = np.max(np.abs(np.diff(measured)))
    check("circular pupil coverage, " + name, error < limit,
          "max error %.4f, largest step %.4f" % (error, jump))


# A near pupil about three pixels wide in radius must still reveal
# the background across a real silhouette, even on a thin rail.
pupil_test("near_ramp_silhouette", 9, 0., 1., .012, dark_subject=True)
pupil_test("near_ramp_thin_rail", 9, 0., .09, .012, width=2, dark_subject=True)
pupil_test("two_pixel_wire", 50, 0., 1., .012, width=2)
pupil_test("dark_branch", 100, 0., 1., .012, width=5, dark_subject=True)
pupil_test("two_near_surfaces", 100, 0., .65, .022)
pupil_test("two_far_surfaces", 0, .5, 1., .045)
pupil_test("coarse_estimator_ramp", 50, 0., 1., .025, cells=8, ramp=16)
pupil_test("fine_estimator_ramp", 50, 0., 1., .025, ramp=6)
pupil_test("boosted_edge", 0, .5, 1., .045, boost=50)
pupil_test("preview_one_pixel_wire", 50, 0., 1., .015, width=1, preview=True)
pupil_test("preview_narrow_branch", 100, 0., 1., .02, width=5, preview=True)

# A noisy, diagonal depth ramp between two defocused surfaces crosses
# the focus plane. The image itself has no sharp surface on that ramp.
def noisy_silhouette(preview, width=0):
    h, w = 512, 800   # enough pixels to exercise the reduced preview
    y, x = np.mgrid[:h, :w]
    edge = x - 240 - .54*y
    if width:
        edge = np.abs(edge) - width/2
    rng = np.random.default_rng(113)
    image = np.where(edge < 0, 14., 124.) + rng.normal(0, 4, edge.shape)
    image = np.repeat(np.clip(image, 0, 255)[..., None], 3, axis=-1)
    depths = .07 + .85*np.clip(.5 + edge/9, 0, 1) + rng.normal(0, .006, edge.shape)
    name = "noisy_edge_%d_%d" % (width, preview)
    pp = blur_pp3(name+".pp3", amount=33, aperture=1.4, depth=50, rng=30)
    result = render(pp, write_png(name+".png", image), name+"_on",
                    write_pgm(name+".pgm", depths), preview=preview)
    # Measure adjacent display values on an 8-bit scale. A spike produces
    # a large jump or a reversal, even when the mean edge looks plausible.
    steps = np.diff(result[20:-20, :, 1] / 257., axis=1)
    jump = np.abs(steps).max()
    # The leading edge of a dark branch falls and its trailing edge rises.
    if width:
        steps = np.where(x[20:-20, :-1]+.5 < 240 + .54*y[20:-20, :-1], -steps, steps)
    reverse = -steps.min()
    check("no sharp flecks at 33, f/1.4, " + name, jump < 26 and reverse < 4,
          "largest step %.2f, reversal %.2f" % (jump, reverse))


for fast in (False, True):
    noisy_silhouette(fast)
    noisy_silhouette(fast, width=16)


# A smooth transition across a rail and sky can pass through focus even
# though neither surface is there. Test both mixed colours at the edge and
# a small depth dropout in the sky. Only a few depth cells span the thin rail.
def rail_edge(preview, cell, width=0, focus=50):
    h, w = 512, 800
    y, x = np.mgrid[:h, :w]
    v, u = np.mgrid[:h//cell, :w//cell]

    def distance(y, x):
        edge = y - (200. if width else 175.) - .035*x
        return np.abs(edge) - width*.5 if width else edge

    sky = np.array([206., 218., 238.])
    rail = np.array([36. if width else 42., 32., 22.])
    edge = distance(y, x)
    coverage = np.clip(.5 + edge/(1.5 if width else 2.), 0., 1.)
    rgb = rail + (sky-rail) * coverage[..., None] ** .48
    dist = distance((v+.5)*cell-.5, (u+.5)*cell-.5)
    ramp = (4 if width else 8) * cell
    depth = .08 + .86*np.clip(.5 + dist/ramp, 0., 1.)
    if not width:
        rgb += np.random.default_rng(119).normal(0., 2., rgb.shape)
        rgb[290:292, 96:98] = [170, 179, 202]
        rgb[320, 201:249] = [165, 180, 210]
        if cell == 1:
            depth[290:292, 96:98] = .50
            depth[320, 201:249] = .50
    name = "rail_%d_%d_%d_%d" % (cell, preview, width, focus)
    pp = blur_pp3(name+".pp3", amount=33, aperture=1.4, depth=focus, rng=30)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", depth), preview=preview) / 257.
    if width:
        crop = result[160:270, 20:-20, 1]
        along = np.abs(np.diff(crop, axis=1)).max()
        across = np.abs(np.diff(crop, axis=0)).max()
        check("no broken thin rail, " + name, along < 12 and across < 64,
              "largest step along %.2f, across %.2f" % (along, across))
    else:
        reverse = -np.diff(result[150:230, 20:-20], axis=0).min()
        spike = np.abs(np.diff(result[265:340, 32:-32], axis=0)).max()
        check("defocused rail, " + name, reverse < 4 and spike < 5,
              "largest reversal %.2f, isolated step %.2f" % (reverse, spike))


# A real wire at the focus distance has its own colour and must stay sharp.
def focused_wire(preview):
    h, w = 512, 800
    rgb = np.full((h, w, 3), 215., dtype=float)
    rgb[251] = [30., 42., 65.]
    depth = np.full((h, w), .93)
    depth[251] = .50
    name = "focused_wire_%d" % preview
    pp = blur_pp3(name+".pp3", amount=33, aperture=1.4, depth=50, rng=30)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", depth), preview=preview) / 257.
    contrast = (result[250, 16:-16, 1] - result[251, 16:-16, 1]).min()
    check("retain a focused one-pixel wire, " + name, contrast > (125. if preview else 160.),
          "minimum contrast %.2f" % contrast)


for fast in (False, True):
    focused_wire(fast)
    for cells in (1, 4):
        rail_edge(fast, cells)
        rail_edge(fast, cells, width=10)
        rail_edge(fast, cells, width=10, focus=94)

# Textured silhouettes contain colours that don't belong to either
# plateau, e.g. glints on the near surface and wires behind it. A ramp
# through focus should not leave a sharp copy of those features.
def overlap(preview, cell, offset, noisy):
    h, w = 512, 800
    y, x = np.mgrid[:h, :w]
    v, u = np.mgrid[:h//cell, :w//cell]

    def edge(y, x):
        return y - 238. - .08*x - 24.*np.sin(x*.018)

    dist = edge(y, x)
    rgb = np.where((dist < 0)[..., None], [121., 103., 89.], [158., 175., 194.])
    rgb[(dist >= 0) & ((x % 37 == 0) | (y % 13 == 0))] = [29., 23., 14.]
    rgb[(dist < 0) & ((x + 2*y) % 21 == 0)] = [235., 231., 210.]
    rgb += np.random.default_rng(100).normal(0., 2., rgb.shape)
    z = edge((v+.5)*cell-.5, (u+.5)*cell-.5)
    depths = .09 + .82*np.clip(.5 + (z+offset)/(9*cell), 0., 1.)
    if noisy:
        depths += np.random.default_rng(123).normal(0., .012, depths.shape)
    name = "overlap_%d_%d_%d_%d" % (preview, cell, offset, noisy)
    pp = blur_pp3(name+".pp3", amount=33, aperture=1.4, depth=50, rng=30)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", depths), preview=preview)
    patch = result[180:355, 32:-32] / 257.
    neighbours = .25*(patch[1:-1, 2:] + patch[1:-1, :-2] + patch[2:, 1:-1] + patch[:-2, 1:-1])
    spike = np.abs(patch[1:-1, 1:-1] - neighbours).max()
    jump = np.abs(np.diff(patch, axis=1)).max()
    check("textured " + name, spike < 12 and jump < 18,
          "largest spike %.2f, step %.2f" % (spike, jump))


for fast in (False, True):
    for cells in (1, 4):
        for noise in (False, True):
            overlap(fast, cells, 0, noise)
            overlap(fast, cells, -2*cells, noise)


# A real third plane has its own depth support. Keep its texture as the
# out-of-focus foreground and background meet its sides.
def focused_strip(preview):
    y, x = np.mgrid[:512, :800]
    stripe = (y >= 229) & (y < 269)
    z = np.where(y < 229, .08, np.where(y < 269, .5, .92))
    rgb = np.where((x % 4) < 2, 185., 65.)
    rgb = np.repeat(np.where(stripe, rgb, 142.)[..., None], 3, axis=-1)
    name = "third_plane_%d" % preview
    pp = blur_pp3(name+".pp3", amount=33, aperture=1.4, depth=50, rng=30)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", z), preview=preview)
    profile = result[249, 20:-20, 1] / 257.
    contrast = (profile[::4] - profile[2::4]).min()
    check("focused plane, " + name, contrast > 115, "central contrast %.2f" % contrast)


for fast in (False, True):
    focused_strip(fast)

# A softly focused bright contour crosses a dark, defocused background
# stripe. A coarse offset depth ramp should not leave the stripe sharp
# where it meets the subject, or cut into the subject to hide it.
def focus_contour(preview, offset, turn):
    h, w = 512, 800
    y, x = np.mgrid[:h, :w]
    v, u = np.mgrid[:h//4, :w//4]

    def edge(y, x):
        return x - 340. - .17*y - 6.*np.sin(y*.025)
    dist = edge(y, x)
    alpha = np.clip(.5 - dist/6., 0., 1.)[..., None]
    bg = np.where((y[..., None] % 36 < 9), [14., 20., 31.], [182., 200., 229.])
    fg = np.array([199., 215., 220.])
    rgb = np.sqrt(alpha*fg**2+(1.-alpha)*bg**2)
    rgb[dist < -12.] = [112., 138., 159.]
    z = edge((v+.5)*4-.5, (u+.5)*4-.5)
    depth = .04 + .68*np.clip(.5 + (z-offset)/22., 0., 1.)
    if turn:
        rgb = np.rot90(rgb)
        depth = np.rot90(depth)
    name = "focus_contour_%d_%d_%d" % (preview, offset, turn)
    pp = blur_pp3(name+".pp3", amount=33, aperture=1.4, depth=9, rng=30, bokeh=50)
    image = write_png(name+".png", rgb)
    result = render(pp, image, name+"_on", write_pgm(name+".pgm", depth), preview=preview)/257.
    if turn:
        result = np.rot90(result, -1)
    stripe = (y % 36 == 4) & (y > 32) & (y < h-32)
    band = stripe & (dist > 2.) & (dist < 7.)
    ref = stripe & (dist > 24.) & (dist < 30.)
    rim = stripe & (dist > -9.) & (dist < -5.)
    # The centre of a stripe can be correct while its ends still
    # leave a hard seam. Check the full transition along the silhouette.
    seam = (dist[1:] > -2.) & (dist[1:] < 10.) & (y[1:] > 40) & (y[1:] < h-40)
    jump = np.abs(np.diff(result[..., 1], axis=0))[seam].max()
    check("stripe ends " + name, jump < 24., "largest step %.1f" % jump)
    trough = np.percentile(result[band, 1], 2)
    plateau = np.median(result[ref, 1])
    detail = np.percentile(result[rim, 1], 2)
    check("soft silhouette " + name, trough > plateau-22. and detail > 202.,
          "edge %.1f, distant stripe %.1f, rim %.1f" % (trough, plateau, detail))


for fast in (False, True):
    for shift in (3, 8, 11):
        focus_contour(fast, shift, shift == 11)


# A curved, low-saturation silhouette with a narrow colour fringe and
# a section of genuine saturated trim on the same boundary.
def curved_rim(preview):
    h, w, cell = 512, 800, 4
    y, x = np.mgrid[:h, :w]
    v, u = np.mgrid[:h//cell, :w//cell]

    def distance(y, x):
        return y - 242. - .09*x - 14.*np.sin(.073*x)

    d = distance(y, x)
    mix = np.clip(.5 + d/5., 0., 1.)[..., None]
    rgb = [134., 120., 108.] + mix*[72., 77., 80.]
    rim = (d >= -4.) & (d <= -1.)
    rgb[rim] += [9., -4., 6.]
    rgb[rim & (x > 600)] = [198., 58., 119.]
    grid = distance((v+.5)*cell-.5, (u+.5)*cell-.5)
    depth = .04 + .7*np.clip((grid+5.)/22., 0., 1.)
    name = "curved_rim_%d" % preview
    pp = blur_pp3(name+".pp3", amount=34, aperture=1.4, depth=9, rng=30)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", depth), preview=preview)/257.
    tint = .5*(result[..., 0]+result[..., 2])-result[..., 1]
    fringe = tint[rim & (x > 48) & (x < 552)]
    trim = tint[rim & (x > 648) & (x < w-48)]
    fringe_peak = np.percentile(fringe, 95)
    trim_level = np.median(trim)
    check("curved edge fringe " + name, fringe_peak < 6.,
          "95th percentile colour excess %.1f" % fringe_peak)
    check("saturated edge detail " + name, trim_level > 80.,
          "median colour excess %.1f" % trim_level)


for fast in (False, True):
    curved_rim(fast)


# A shallow depth gradient can steepen abruptly at a map cell boundary.
# Move a smooth highlight across the boundary to cover six alignments.
def varying_slope(preview):
    h, w, cell = 240, 3000, 6
    y, x = np.mgrid[:h, :w]
    v, _ = np.mgrid[:h//cell, :w//cell]
    d = y - 124. - (x//500 - 2)
    rgb = np.repeat(np.interp(d, [-20., -6., -1., 2., 5., 10.],
                              [125., 145., 164., 136., 52., 42.])[..., None], 3, axis=-1)
    depth = np.interp(v-20, [-5., -2., -1., 0., 1., 2., 4.], [.09, .20, .30, .32, .82, .89, .92])
    name = "cell_slope_%d" % preview
    pp = blur_pp3(name+".pp3", amount=18, aperture=1.4, depth=9, rng=30, bokeh=50)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", depth), preview=preview)/257.
    profiles = result[118:129, 250::500, 1]
    kink = np.abs(np.diff(profiles, n=2, axis=0)).max()
    check("smooth change of blur radius " + name, kink < 9.,
          "largest change in slope %.2f" % kink)


# A grey object over a warm background with a dark bar behind it.
# Preserve a saturated stripe while suppressing weak magenta and green
# excursions on the same edge, even as the background brightness reverses.
def mixed_rim(preview):
    h, w, cell = 256, 1600, 4
    y, x = np.mgrid[:h, :w]
    v, _ = np.mgrid[:h//cell, :w//cell]
    d = y - 119.
    mix = np.clip((d - 1.)/7., 0., 1.)[..., None]
    rgb = 126. + mix*[58., 43., 20.]
    rgb[d > 13.] = [63., 49., 31.]
    rim = (d >= -3.) & (d <= 1.)
    rgb[rim & (x < 260)] += [9., -4., 6.]
    rgb[rim & (x >= 260) & (x < 520)] += [-6., 4., -9.]
    rgb[rim & (x >= 520)] = [212., 55., 140.]
    grid = (v+.5)*cell-.5-119.
    depth = .09 + .8*np.clip((grid+4.)/24., 0., 1.)
    name = "mixed_rim_%d" % preview
    pp = blur_pp3(name+".pp3", amount=18, aperture=1.4, depth=9, rng=30, bokeh=50)
    result = render(pp, write_png(name+".png", rgb), name+"_on",
                    write_pgm(name+".pgm", depth), preview=preview)/257.
    tint = .5*(result[..., 0]+result[..., 2])-result[..., 1]
    magenta = tint[rim & (x > 32) & (x < 228)].max()
    green = -tint[rim & (x > 292) & (x < 488)].min()
    trim = np.median(tint[rim & (x > 552) & (x < w-32)])
    check("two-sided colour fringe " + name, max(magenta, green) < 5.,
          "magenta %.2f, green %.2f" % (magenta, green))
    check("coloured trim on a textured background " + name, trim > 90.,
          "median colour excess %.1f" % trim)


for fast in (False, True):
    varying_slope(fast)
    mixed_rim(fast)


def near_ramp(amount, preview=False):
    h, w = 400, 960
    y, x = np.mgrid[:h, :w]
    d = y - 184. - .08*x - 5.*np.sin(x*.045)
    scene = np.full((h, w, 3), 76, dtype=np.uint8)
    scene[d >= 0.] = 230
    # A sloping dark surface crosses several small foreground discs
    # just before it occludes the bright, distant background.
    depth = np.where(d < 0., .22*np.clip((-d-1.)/17., 0., 1.), 1.)
    name = "near_ramp_%d_%d" % (amount, preview)
    pp = blur_pp3(name+".pp3", amount=amount, aperture=1.4, depth=22)
    result = render(pp, write_png(name+".png", scene), name+"_on",
                    write_pgm(name+".pgm", depth), preview=preview, refine=False)/257.
    # Measure inside the silhouette, beyond the true reach of the pupil.
    interior = (d < -5.5) & (d > -17.) & (x > 20) & (x < w-20)
    error = np.max(np.abs(result[interior] - 76.))
    check("no background leak inside " + name, error < .6,
          "peak interior error %.2f levels" % error)


for amount in (27, 33, 39):
    near_ramp(amount)
near_ramp(33, preview=True)


# A large foreground disc covers part of a more distant blurred rail.
# The few rail samples left inside the occluder must not form opaque arcs.
def hidden_rail(preview):
    h, w = 512, 800
    y, x = np.mgrid[:h, :w]
    edge = x - 362. - .19*y - 10.*np.sin(y*.04)
    rail = (y > 95) & (y < 404)
    front = edge < 0.
    rgb = np.where(front, 129., np.where(rail, 39., 222.))
    depth = np.where(front, .03, np.where(rail, .72, 1.))
    name = "occluded_rail_%d" % preview
    pp = blur_pp3(name+".pp3", amount=100, aperture=1.4, depth=97, rng=30)
    image = write_png(name+".png", np.repeat(rgb[..., None], 3, axis=2))
    result = render(pp, image, name+"_on", write_pgm(name+".pgm", depth),
                    refine=False, preview=preview)[..., 1]/257.
    steps = np.abs(np.diff(result, axis=1))
    # Include the endpoint where the two pupils and the sky meet.
    corner = steps[364:422, 379:499].max()
    contrast = result[220, 361] - result[220, 470]
    check("partially hidden rail " + name, corner < 14. and contrast > 86.,
          "largest step %.2f, contrast %.2f" % (corner, contrast))


# Use a wide test frame so even the near-focus setting blurs the
# foreground by several pixels. The bright background reaches its
# depth plateau before the last mixed pixels of the optical edge.
def optical_edge(focus, preview):
    h, w, cell = (512, 848, 4) if focus == 92 else (320, 1728, 4)
    y, x = np.mgrid[:h, :w]
    v, u = np.mgrid[:h//cell, :w//cell]

    def distance(y, x):
        return x - 385. - .17*y - 7.*np.cos(.034*y)

    width, onset, ramp = (13., 8., 9.) if focus == 92 else (4., 6., 28.)
    coarse = distance((v+.5)*cell-.5, (u+.5)*cell-.5)
    alpha = np.clip(.5 + distance(y, x)/width, 0., 1.)[..., None]
    scene = np.sqrt(np.array([85., 76., 67.])**2*(1.-alpha) + np.array([204., 214., 224.])**2*alpha)
    depth = np.clip((coarse+onset)/ramp, 0., 1.)
    name = "optical_edge_%d_%d" % (focus, preview)
    pp = blur_pp3(name+".pp3", amount=100, depth=focus, aperture=1.4, rng=30)
    out = render(pp, write_png(name+".png", scene), name+"_on",
                 write_pgm(name+".pgm", depth), preview=preview)/257.
    delta = np.diff(out[45:-45, :, 1], axis=1)
    check("mixed optical edge " + name, -delta.min() < 6. and delta.max() < 32.,
          "peak reversal %.2f, largest step %.2f" % (-delta.min(), delta.max()))


for fast in (False, True):
    hidden_rail(fast)
    optical_edge(92, fast)
    optical_edge(9, fast)


# A defocused light should have an n-fold outline for the chosen blade
# count. Check the image itself, including named lenses and fast preview.
def shape_series(lens, preview):
    h, w = 432, 800  # large enough to enter the interactive renderer
    cy, cx = h//2, w//2
    target = np.full((h, w, 3), 20, dtype=np.uint8)
    target[cy-1:cy+2, cx-1:cx+2] = 255
    name = "shape_%s_%d" % ("preset" if lens else "custom", preview)
    image = write_png(name+".png", target)
    depth = write_pgm(name+".pgm", np.ones((h, w)))
    y, x = np.mgrid[-56:57, -56:57]
    angle = np.arctan2(y, x)
    modes = np.exp(1j*np.arange(5, 9)[:, None, None]*angle)

    def highlight(token):
        tag = name+"_"+token.replace(":", "_")
        pp = blur_pp3(tag+".pp3", amount=70, lens=lens, aperture=1.4, bokeh=50, shape=token)
        out = render(pp, image, tag+"_on", depth, preview=preview)
        patch = linear(out[cy-56:cy+57, cx-56:cx+57, 1])
        return np.maximum(0., patch-patch[0, 0])

    for blades in (0, 5, 6, 7, 8):
        token = "%dblade" % blades if blades else "circle"
        light = highlight(("override:" if lens else "")+token)
        response = np.abs(np.sum(light*modes, axis=(1, 2)))/max(light.sum(), 1e-10)
        if blades:
            ok = response.argmax()+5 == blades and response.max() > .012
        else:
            circle = light
            ok = light.sum() > 0. and response.max() < .01
        check(name+" "+token, ok, "angular response %.3f" % response.max())

    if lens and not preview:
        # Old profiles store the dormant custom shape next to the lens.
        native = highlight("circle")
        check("named lens ignores old inactive shape", np.array_equal(native, highlight("5blade")))
        check("explicit circle replaces the lens iris", not np.array_equal(native, circle))


for fast in (False, True):
    shape_series("", fast)
    shape_series("pentax-takumar-50-1.4", fast)


def pentagon_tip():
    # At this size the gather reaches 20 cells. A pentagon of equal
    # area has a vertex nearly 15% farther out than the circle.
    h, w = 960, 2000
    cy, cx = 482, 1002
    name = "shape_corner"
    target = np.full((h, w, 3), 20, dtype=np.uint8)
    target[cy-1:cy+2, cx-1:cx+2] = 255
    pp = blur_pp3(name+".pp3", amount=100, bokeh=100, shape="5blade")
    out = render(pp, write_png(name+".png", target), name+"_on",
                 write_pgm(name+".pgm", np.ones((h, w))))
    strip = linear(out[:, cx-12:cx+13, 1])
    strip -= strip[0, 0]
    rows = np.flatnonzero(strip.max(axis=1) > .25*strip[cy, 12])
    reach = cy-rows[0] if rows.size else 0
    check("unclipped pentagon tip", 112 <= reach <= 119, "extent %d px" % reach)


pentagon_tip()


# --- 5: lens signatures on one far light ------------------------------------
scene = np.full((H, W, 3), BG, np.float64)
scene[H // 2 - 2:H // 2 + 3, W // 2 - 2:W // 2 + 3] = 255
light_png = write_png("light.png", scene)
light_pgm = write_pgm("light.pgm", np.where(scene[..., 0] > 100, 1.0, 1.0))
focus_near = write_pgm("near_focus.pgm", np.ones((H, W)))   # all far; focus depth 0 = nearest


def disc(lens, aperture=1.4, amount=100):
    tag = (lens or "generic").replace(".", "_") + "_f%d" % round(aperture * 10)
    img = render(blur_pp3("lens_%s.pp3" % tag, amount=amount, lens=lens, aperture=aperture),
                 light_png, "lens_%s" % tag, focus_near)
    return linear(img)[..., 1] - floor_light


floor_light = linear(render(OFF, light_png, "light_off"))[..., 1][8, 8]


def rim_over_centre(d):
    cy, cx = H // 2, W // 2
    row = d[cy]
    r = half_width(row[cx - 200:cx + 200] + 1e-9, 0.0)
    centre = d[cy - 1:cy + 2, cx - 1:cx + 2].mean()
    rim = np.mean([d[cy, int(cx + 0.85 * r)], d[cy, int(cx - 0.85 * r)],
                   d[int(cy + 0.85 * r), cx], d[int(cy - 0.85 * r), cx]])
    return rim / max(centre, 1e-9), r


generic = disc("")
flat, r_generic = rim_over_centre(generic)
check("generic lens: an even disc", 0.7 < flat < 1.4, "rim/centre %.2f, radius %.1f" % (flat, r_generic))
ratio, r = rim_over_centre(disc("meyer-trioplan-100-2.8", 2.8))
check("Trioplan: bright rim (soap bubble)", ratio > 2.0, "rim/centre %.2f, radius %.1f" % (ratio, r))
# A fading disc's half-maximum width is well inside its rim: measure at the
# nominal radius (focal length over f-number against the generic 50/1.4).
apd = disc("fujifilm-xf-56-1.2-apd", 1.2)
nominal = r_generic * (56 / 1.2) / (50 / 1.4)
cy, cx = H // 2, W // 2
edge_level = np.mean([apd[cy, int(cx + 0.85 * nominal)], apd[cy, int(cx - 0.85 * nominal)]])
ratio = edge_level / apd[cy - 1:cy + 2, cx - 1:cx + 2].mean()
check("XF 56 APD: disc fades toward its edge", ratio < 0.25, "rim/centre %.2f at %.0f px" % (ratio, 0.85 * nominal))
d = disc("reflex-nikkor-500-8", 8, amount=60)
ratio, r = rim_over_centre(d)
check("Reflex-Nikkor: a ring", ratio > 8.0, "rim/centre %.1f, radius %.1f" % (ratio, r))
d = disc("anamorphic-2x-50-2", 2)
cy, cx = H // 2, W // 2
tall = half_width(d[:, cx] + 1e-9, 0.0)
wide = half_width(d[cy, cx - 200:cx + 200] + 1e-9, 0.0)
check("anamorphic: an oval twice as tall as wide", abs(tall / max(wide, 1e-6) - 2.0) < 0.35,
      "%.1f x %.1f" % (2 * wide, 2 * tall))
d85 = disc("canon-ef-85-1.2l", 1.2, amount=40)
_, r85 = rim_over_centre(d85)
d85s = disc("canon-ef-85-1.2l", 2.4, amount=40)
_, r85s = rim_over_centre(d85s)
check("stopping down two stops halves the disc", abs(r85 / max(r85s, 1e-6) - 2.0) < 0.3,
      "f/1.2 %.1f px, f/2.4 %.1f px" % (r85, r85s))

# Cat eye: a far light in the corner is narrower along the radius.
scene = np.full((H, W, 3), BG, np.float64)
ccx, ccy = W - 70, H // 2
scene[ccy - 2:ccy + 3, ccx - 2:ccx + 3] = 255
side_png = write_png("side.png", scene)
img = render(blur_pp3("cat.pp3", amount=70, lens="helios-44-2-58-2", aperture=2), side_png, "cat", focus_near)
d = linear(img)[..., 1] - floor_light
radial = half_width(d[ccy, ccx - 60:ccx + 60] + 1e-9, 0.0)
tangential = half_width(d[:, ccx] + 1e-9, 0.0)
check("Helios: cat eye off axis (disc narrower along the radius)", radial < 0.85 * tangential,
      "radial %.1f px, tangential %.1f px" % (radial, tangential))

# --- 7: a coarse, misplaced depth edge is put back on the picture's edge -----
# Subject: flat and bright, in focus. Background: fine stripes, far. The
# depth map is 8x coarser than the picture and its edge sits 6 px inside the
# background, as an estimator's does. Unrefined, the stripes next to the
# subject stay sharp (the halo); refined, they blur right up to it.
BW, BH = 1440, 720
EDGE = BW // 2
scene = np.zeros((BH, BW, 3))
scene[:, :EDGE] = 225
stripes = np.where((np.arange(BW) // 2) % 2 == 0, 30, 110)
scene[:, EDGE:] = stripes[None, EDGE:, None]
halo_png = write_png("halo.png", scene)
coarse = np.zeros((BH // 8, BW // 8))
coarse[:, (EDGE + 6) // 8 + 1:] = 1.0
coarse[:, (EDGE + 6) // 8] = ((EDGE + 6) % 8) / 8.0
halo_pgm = write_pgm("halo.pgm", coarse)


def stripe_contrast(img, x0, x1):
    band = linear(img)[BH // 2 - 20:BH // 2 + 20, x0:x1, 1].mean(axis=0)
    return band.max() - band.min()


halo_off = render(OFF, halo_png, "halo_off")
full = stripe_contrast(halo_off, EDGE + 40, EDGE + 80)
halo_pp3 = blur_pp3("halo.pp3", amount=40)
refined = render(halo_pp3, halo_png, "halo_refined", halo_pgm)
unrefined = render(halo_pp3, halo_png, "halo_unrefined", halo_pgm, refine=False)
near_refined = stripe_contrast(refined, EDGE + 2, EDGE + 10)
near_unrefined = stripe_contrast(unrefined, EDGE + 2, EDGE + 10)
check("unrefined, a coarse depth edge leaves a sharp halo (the test bites)", near_unrefined > 0.5 * full,
      "stripe contrast beside the subject %.4f of %.4f" % (near_unrefined, full))
check("refined, the background blurs right up to the subject", near_refined < 0.2 * full,
      "stripe contrast beside the subject %.4f of %.4f" % (near_refined, full))
check("...and the subject's own edge is untouched",
      np.array_equal(refined[:, EDGE - 12:EDGE - 1], halo_off[:, EDGE - 12:EDGE - 1]))

# --- 8: the blur is applied to scene light, before exposure and the curves --
# Two stops of exposure compensation must lift a far light's disc four-fold
# (until it clips). Blurred after the curves, as the original look is, the
# light would already have been clipped to white and its disc would not move.
def disc_level(expcomp):
    exposure = "[Exposure]%sAuto=false%sCompensation=%d%sHighlightCompr=0%s" % (chr(10), chr(10), expcomp, chr(10), chr(10))
    pp3 = blur_pp3("ev%d.pp3" % expcomp, amount=50, extra=chr(10) + exposure)
    off = write_pp3("ev%d_off.pp3" % expcomp, "[Lens Blur]%sEnabled=false%s%s" % (chr(10), chr(10) * 2, exposure))
    on = linear(render(pp3, light_png, "ev%d_on" % expcomp, focus_near))[..., 1]
    base = linear(render(off, light_png, "ev%d_off" % expcomp))[..., 1]
    cy, cx = H // 2, W // 2
    return on[cy - 3:cy + 4, cx - 3:cx + 4].mean() - base[8, 8], base[8, 8]


d0, f0 = disc_level(0)
d2, f2 = disc_level(2)
check("two stops of exposure lift the disc four-fold (blur is on scene light)", abs(d2 / max(d0, 1e-9) - 4.0) < 0.8,
      "disc above background: %.4f -> %.4f (x%.2f); background x%.2f" % (d0, d2, d2 / max(d0, 1e-9), f2 / max(f0, 1e-9)))

# --- 9: colour fringe is a graded tint, not a hard ring ----------------------
# A large clipped light far behind focus, drawn by the lens with the most
# longitudinal colour. Around its disc green may lead red and blue, but as a
# ramp: nowhere a pixel that is fully lit in green and unlit in red.
big = np.full((H, W, 3), 4, np.float64)
big[H // 2 - 30:H // 2 + 31, W // 2 - 30:W // 2 + 31] = 255
big_png = write_png("big.png", big)
far_all = write_pgm("far_all.pgm", np.ones((H, W)))
focus_none = blur_pp3("fringe.pp3", amount=100, lens="canon-ef-85-1.2l", aperture=1.2, bokeh=50)
fr = linear(render(focus_none, big_png, "fringe", far_all))
peak = fr[..., 1].max()
excess = (fr[..., 1] - 0.5 * (fr[..., 0] + fr[..., 2])) / max(peak, 1e-9)
check("fringe: green leads red and blue around a far light", excess.max() > 0.02, "largest green excess %.3f of the light" % excess.max())
check("...as a tint, never a hard pure-green ring", excess.max() < 0.45, "largest green excess %.3f of the light" % excess.max())
ring = excess[H // 2] > 0.5 * excess.max()
runs = np.diff(np.nonzero(np.diff(np.concatenate(([0], ring.astype(int), [0]))))[0])[::2]
check("...and wide enough to be a gradient", len(runs) > 0 and runs.max() >= 3, "widest tinted stretch %d px" % (runs.max() if len(runs) else 0))

# --- 10: tilted focus plane: no depth map, sharp along a line ----------------
# Fine vertical stripes over the frame. Plane mode, line through the middle:
# the middle row keeps its pixels, rows above and below lose their contrast,
# and equally (the plane is symmetric in blur size).
stripes2 = np.where((np.arange(W) // 2) % 2 == 0, 30, 200)
plane_png = write_png("plane.png", np.repeat(np.repeat(stripes2[None, :, None], H, axis=0), 3, axis=2))
plane_off = render(OFF, plane_png, "plane_off")
plane_extra = "FocusMode=1" + chr(10) + "PlaneAngle=0" + chr(10)
plane = render(blur_pp3("plane.pp3", amount=60, rng=10, extra=plane_extra), plane_png, "plane_on")


def row_contrast(img, y):
    row = linear(img)[y, W // 4:3 * W // 4, 1]
    return row.max() - row.min()


c_mid, c_top, c_bottom = (row_contrast(plane, y) for y in (H // 2, 12, H - 13))
c_full = row_contrast(plane_off, H // 2)
check("tilted plane: the line of focus keeps its exact pixels", np.array_equal(plane[H // 2 - 2:H // 2 + 3], plane_off[H // 2 - 2:H // 2 + 3]))
check("...blur grows away from it, without a depth map", c_top < 0.3 * c_full and c_bottom < 0.3 * c_full,
      "stripe contrast top %.3f, middle %.3f, bottom %.3f of %.3f" % (c_top, c_mid, c_bottom, c_full))
check("...the same on both sides", abs(c_top - c_bottom) < 0.05 * c_full)
turned = render(blur_pp3("plane90.pp3", amount=60, rng=10, extra="FocusMode=1" + chr(10) + "PlaneAngle=90" + chr(10)),
                plane_png, "plane90")
check("...and the line turns with the angle", np.array_equal(turned[20:H - 20, W // 2 - 1:W // 2 + 2], plane_off[20:H - 20, W // 2 - 1:W // 2 + 2])
      and (linear(turned)[H // 2, 10:60, 1].max() - linear(turned)[H // 2, 10:60, 1].min()) < 0.3 * c_full)

wide_focus = render(blur_pp3("plane-wide.pp3", amount=90, rng=100, extra=plane_extra),
                    plane_png, "plane_wide")
check("maximum depth of field covers a centered tilted plane", np.array_equal(wide_focus, plane_off))

# --- 11: focus glow: a veil around what is bright and in focus ---------------
# One light, everything at the focus distance: nothing is out of focus, so a
# lens without glow changes nothing and one with glow lays a faint halo.
glow_extra = "Glow=100" + chr(10)
none_far = write_pgm("near_all.pgm", np.zeros((H, W)))
g_on = linear(render(blur_pp3("glow.pp3", amount=50, extra=glow_extra), light_png, "glow_on", none_far))[..., 1]
g_off = linear(render(blur_pp3("glow0.pp3", amount=50), light_png, "glow_off", none_far))[..., 1]
g_plain = linear(render(OFF, light_png, "glow_plain"))[..., 1]
cy, cx = H // 2, W // 2
check("no glow: a picture wholly in focus is untouched", np.array_equal(g_off, g_plain))
check("glow: a halo beside a light in focus", g_on[cy, cx + 7] > g_plain[cy, cx + 7] * 1.2,
      "7 px from the light: %.5f, without %.5f" % (g_on[cy, cx + 7], g_plain[cy, cx + 7]))
check("...that keeps the light's core", g_on[cy, cx] > 0.6 * g_plain[cy, cx])
check("...and its energy", abs(g_on.sum() / g_plain.sum() - 1.0) < 0.03, "ratio %.4f" % (g_on.sum() / g_plain.sum()))

# --- 17: stopping down deepens the focus --------------------------------------
# Stripes a little behind the focus distance: soft wide open, untouched at f/8,
# where shrinking the discs alone would still soften them.
stripes = np.zeros((H, W, 3))
stripes[...] = np.where((np.arange(W) // 3) % 2, 170., 60.)[None, :, None]
stripes_png = write_png("stripes17.png", stripes)
behind = np.full((H, W), .15)
behind[:20] = 0.
behind[-20:] = 1.
behind_map = write_pgm("behind17.pgm", behind)
sharp17 = render(OFF, stripes_png, "dof_off")[H // 2, 60:-60]


def left_sharp(aperture, rng):
    img = render(blur_pp3("dof%g_%d.pp3" % (aperture, rng), amount=100, aperture=aperture, rng=rng),
                 stripes_png, "dof%g_%d" % (aperture, rng), behind_map)
    return np.array_equal(img[H // 2, 60:-60], sharp17)


check("a nearby distance is soft wide open and sharp at f/8", not left_sharp(1.4, 30) and left_sharp(8., 30))
check("...but not when the slider asks for a thin focus", not left_sharp(2., 0))

# --- 16: noise ----------------------------------------------------------------
# A flat grey wall, wholly out of focus, with and without noise.
grey = np.full((H, W, 3), 110.)
grainy = grey + np.random.default_rng(16).normal(0, 4, grey.shape)
noise_pp = blur_pp3("noise.pp3", amount=60)
all_far = write_pgm("noise_far.pgm", np.ones((H, W)))


def fine_noise(img):
    d = img[41:-41, 41:-41] - .25 * (img[40:-42, 41:-41] + img[42:-40, 41:-41]
                                     + img[41:-41, 40:-42] + img[41:-41, 42:-40])
    return d.std() / 257.


grainy_png = write_png("noise.png", grainy)
before = render(OFF, grainy_png, "noise_off")
after = render(noise_pp, grainy_png, "noise_on", all_far, noise=True)
gone = render(noise_pp, grainy_png, "noise_gone", all_far)
clean = render(noise_pp, write_png("clean.png", grey), "noise_clean", all_far, noise=True)
check("a blurred wall keeps its noise", .6 < fine_noise(after) / fine_noise(before) < 1.1 and fine_noise(gone) < .2 * fine_noise(before),
      "%.2f of %.2f, blur alone %.2f" % (fine_noise(after), fine_noise(before), fine_noise(gone)))
check("...and its brightness", abs(after.mean() - before.mean()) / 257. < .5, "%.2f, was %.2f" % (after.mean() / 257., before.mean() / 257.))
check("a clean wall stays clean", fine_noise(clean) < .05, "%.3f" % fine_noise(clean))

# --- 6: the original look is untouched ---------------------------------------
legacy = write_pp3("legacy.pp3", "[Lens Blur]\nEnabled=true\nAmount=30\nShape=6blade\nCatEye=20\nBokeh=50\nDepth=50\nRange=30\n")
new = render(legacy, lights_png, "legacy_new")
check("a pp3 without Model still blurs (original look)", not np.array_equal(new, render(OFF, lights_png, "legacy_off")))
if OLD_CLI:
    old = render(legacy, lights_png, "legacy_old", cli=OLD_CLI)
    check("...bit-identical to the previous binary", np.array_equal(new, old))

print()
print("work dir:", WORK)
if failures:
    sys.exit("%d check(s) failed: %s" % (len(failures), ", ".join(failures)))
print("all checks passed")
