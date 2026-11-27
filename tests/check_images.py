"""Checks on the PNGs produced by tests/run.sh against the simulated scanner."""
import sys
import numpy as np
from PIL import Image

out = sys.argv[1]
errors = []


def load(name):
    return Image.open(f"{out}/{name}")


def expect(cond, msg):
    if not cond:
        errors.append(msg)


sizes = {
    "raw.png": ((2486, 3508), "RGB"),
    "color.png": ((2486, 3508), "RGB"),
    "gray.png": ((2486, 3508), "L"),
    "text.png": ((2486, 3508), "L"),
    "150.png": ((1243, 1754), "RGB"),
    "strip.png": ((2486, 591), "RGB"),
    "letter.png": ((2556, 3300), "RGB"),
}
for name, (size, mode) in sizes.items():
    im = load(name)
    expect(im.size == size, f"{name}: size {im.size}, expected {size}")
    expect(im.mode == mode, f"{name}: mode {im.mode}, expected {mode}")
    dpi = im.info.get("dpi", (0, 0))[0]
    want = 150 if name == "150.png" else 300
    expect(abs(dpi - want) < 1, f"{name}: dpi {dpi}, expected {want}")

text = np.asarray(load("text.png"))
expect(set(np.unique(text)) <= {0, 255}, "text.png is not pure black/white")
expect((text == 0).mean() > 0.05, "text.png has almost no black")

# Calibration: a white sheet must come out flat; uncalibrated it shows column bands.
white = np.asarray(load("white.png")).astype(float)
raw = np.asarray(load("white-raw.png")).astype(float)
col_white = white[200:-200].mean(axis=0)  # per column, per channel
col_raw = raw[200:-200].mean(axis=0)
print(f"    white sheet column spread: calibrated {np.ptp(col_white, axis=0).round(1)}, "
      f"uncalibrated {np.ptp(col_raw, axis=0).round(1)}")
expect(np.ptp(col_white, axis=0).max() <= 3, "calibrated white sheet still has column bands")
expect(np.ptp(col_raw, axis=0).max() >= 10, "uncalibrated white sheet unexpectedly flat (fake not banded?)")
expect(white.mean() > 240, f"calibrated white sheet is not white (mean {white.mean():.1f})")

# Mirroring + colour order: the red block (sensor x 600..1200) lands at output x ≈ 1332..1932.
color = np.asarray(load("color.png")).astype(int)
r, g, b = color[1750, 1632]
expect(r > g + 80 and r > b + 80, f"red block not red at expected position: {r, g, b}")
r2, g2, b2 = color[1750, 300]
expect(abs(r2 - g2) < 15, f"background has a colour cast: {r2, g2, b2}")

# Gray ramp (rows 2800..3200) must be monotonic left→right after un-mirroring: sensor x rises,
# output x falls → brightness falls left to right.
gray = np.asarray(load("gray.png")).astype(float)
ramp = gray[3000, 100:2400:100]
expect(np.all(np.diff(ramp) <= 1), f"gray ramp is not monotonic: {ramp}")

# Mid-tone background (0.88 reflectance, rows 2..28): flat only with calibration.
for name, flat in (("color.png", True), ("raw.png", False)):
    band = np.asarray(load(name)).astype(float)[2:28].mean(axis=0)
    spread = np.ptp(band, axis=0).max()
    print(f"    {name} background column spread {spread:.1f}")
    expect(spread <= 3 if flat else spread >= 10, f"{name}: background spread {spread:.1f}")

if errors:
    for e in errors:
        print("    -", e)
    sys.exit(1)
