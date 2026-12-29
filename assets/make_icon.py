"""Generate the WinkUp application icon.

The icon is a magnifying glass whose lens contains the four-pane Windows logo.
Rendered analytically with signed-distance fields at 2x supersampling, then
downsampled and packed into a multi-resolution Windows .ico file.
"""
from pathlib import Path
import numpy as np
from PIL import Image, ImageFilter

S = 2  # supersampling factor (working canvas = 1024 * S)
N = 1024 * S
ROOT = Path(__file__).resolve().parent
ASSETS = ROOT
UI = ROOT.parent / "ui"

yy, xx = np.mgrid[0:N, 0:N].astype(np.float32)
xx = (xx + 0.5) / S
yy = (yy + 0.5) / S
SOFT = 0.75  # edge antialias width in 1024-space


def rgba(r, g, b, a=None):
    if a is None:
        return np.array([r, g, b], dtype=np.float32) / 255.0
    return np.array([r, g, b, a], dtype=np.float32) / 255.0


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def cover(sd):
    return np.clip(0.5 - sd / SOFT, 0.0, 1.0)


def sd_circle(cx, cy, r):
    return np.hypot(xx - cx, yy - cy) - r


def sd_round_rect(cx, cy, hw, hh, r):
    qx = np.abs(xx - cx) - (hw - r)
    qy = np.abs(yy - cy) - (hh - r)
    return (np.hypot(np.maximum(qx, 0.0), np.maximum(qy, 0.0))
            + np.minimum(np.maximum(qx, qy), 0.0) - r)


def sd_capsule(ax, ay, bx, by, r):
    pax, pay = xx - ax, yy - ay
    bax, bay = bx - ax, by - ay
    h = np.clip((pax * bax + pay * bay) / (bax * bax + bay * bay), 0.0, 1.0)
    return np.hypot(pax - bax * h, pay - bay * h) - r


def linear_rgb(c0, c1, x0, y0, x1, y1):
    dx, dy = x1 - x0, y1 - y0
    t = ((xx - x0) * dx + (yy - y0) * dy) / (dx * dx + dy * dy)
    t = np.clip(t, 0.0, 1.0)[..., None]
    return np.array(c0, dtype=np.float32) * (1.0 - t) + np.array(c1, dtype=np.float32) * t


def blur(arr, radius):
    im = Image.fromarray(np.clip(arr * 255.0, 0, 255).astype(np.uint8), "L")
    im = im.filter(ImageFilter.GaussianBlur(radius * S))
    return np.asarray(im).astype(np.float32) / 255.0


def shift(arr, dx, dy):
    out = np.zeros_like(arr)
    ix, iy = int(round(dx * S)), int(round(dy * S))
    h, w = arr.shape
    xs_src = slice(max(0, -ix), min(w, w - ix))
    ys_src = slice(max(0, -iy), min(h, h - iy))
    xs_dst = slice(max(0, ix), min(w, w + ix))
    ys_dst = slice(max(0, iy), min(h, h + iy))
    out[ys_dst, xs_dst] = arr[ys_src, xs_src]
    return out


# Premultiplied accumulator
acc_rgb = np.zeros((N, N, 3), dtype=np.float32)
acc_a = np.zeros((N, N), dtype=np.float32)


def composite(rgb, a):
    global acc_rgb, acc_a
    if rgb.ndim == 1:
        rgb = rgb[None, None, :]
    acc_rgb = rgb * a[..., None] + acc_rgb * (1.0 - a[..., None])
    acc_a = a + acc_a * (1.0 - a)


# Geometry
CX, CY = 416.0, 404.0
R_OUT = 292.0
R_IN = 230.0
DIR = 0.70710678
AX, AY = CX + DIR * 268.0, CY + DIR * 268.0
BX, BY = CX + DIR * 640.0, CY + DIR * 640.0
HANDLE_R = 54.0

ring_sd = np.maximum(sd_circle(CX, CY, R_OUT), -sd_circle(CX, CY, R_IN))
handle_sd = sd_capsule(AX, AY, BX, BY, HANDLE_R)
union_sd = np.minimum(ring_sd, handle_sd)
union_a = cover(union_sd)

# 1. Soft drop shadow below the whole glass
shadow = blur(shift(union_a, 10.0, 18.0), 20.0) * 0.34
composite(rgba(5, 32, 92), shadow)

# 2. Handle (drawn below the ring)
handle_a = cover(handle_sd)
handle_rgb = linear_rgb(rgba(62, 158, 255), rgba(8, 64, 168), AX - 30, AY - 30, BX + 26, BY + 26)
# Slightly darker edge rim
rim = smoothstep(-12.0, 0.0, handle_sd)
handle_rgb = handle_rgb * (1.0 - 0.22 * rim[..., None]) + rgba(4, 40, 120) * (0.22 * rim[..., None])
# Glossy stripe on the upper-right flank of the handle
HX, HY = BX - AX, BY - AY
HL = float(np.hypot(HX, HY))
NX, NY = HY / HL, -HX / HL  # perpendicular pointing up-right
gloss_sd = sd_capsule(AX + NX * 17.0, AY + NY * 17.0, BX + NX * 17.0 - HX / HL * 30.0, BY + NY * 17.0 - HY / HL * 30.0, 13.0)
gloss_a = cover(gloss_sd) * handle_a * 0.38
handle_rgb = handle_rgb * (1.0 - gloss_a[..., None]) + np.array([1.0, 1.0, 1.0], dtype=np.float32) * gloss_a[..., None]
composite(handle_rgb, handle_a)

# 3. Lens interior: bright glass disc with radial shading
inner_sd = sd_circle(CX, CY, R_IN + 1.5)
inner_a = cover(inner_sd)
dist = np.hypot(xx - CX, yy - CY) / R_IN
inner_rgb = linear_rgb(rgba(255, 255, 255), rgba(214, 233, 255), 0, 0, 1024, 1024)
inner_rgb = inner_rgb * 0.55 + (rgba(255, 255, 255) * (1.0 - smoothstep(0.25, 1.0, dist))[..., None]
                              + rgba(226, 240, 255) * smoothstep(0.25, 1.0, dist)[..., None]) * 0.45
# Inner shadow just beneath the ring for depth
inner_shadow = smoothstep(0.80, 1.0, dist) * 0.26
inner_rgb = inner_rgb * (1.0 - inner_shadow[..., None]) + rgba(16, 64, 140) * inner_shadow[..., None]
composite(inner_rgb, inner_a)

# 4. Glass reflection arc near the upper-left inner rim
theta = np.arctan2(yy - CY, xx - CX)
arc_r = np.hypot(xx - CX, yy - CY)
ang_c = np.deg2rad(-128.0)
dang = np.arctan2(np.sin(theta - ang_c), np.cos(theta - ang_c))
arc_band = cover(np.maximum(np.abs(arc_r - (R_IN - 30.0)) - 11.0, np.abs(dang) * 170.0 - 68.0))
arc_band = np.minimum(cover(np.abs(arc_r - (R_IN - 30.0)) - 11.0),
                      smoothstep(1.55, 0.95, np.abs(dang)))
arc_band = blur(arc_band, 1.4) * 0.55 * inner_a
composite(rgba(255, 255, 255), arc_band)

# 5. Ring
ring_a = cover(ring_sd)
ring_rgb = linear_rgb(rgba(104, 203, 255), rgba(9, 80, 204), 150, 120, 690, 700)
# Outer rim highlight on the upper-left
outer_rim = np.maximum(sd_circle(CX, CY, R_OUT - 4.5), -sd_circle(CX, CY, R_OUT - 7.5 + 3.0))
outer_a = cover(np.maximum(sd_circle(CX, CY, R_OUT - 5.0), -sd_circle(CX, CY, R_OUT - 11.0)))
outer_a = outer_a * smoothstep(0.55, 0.05, ((xx - CX) + (yy - CY)) / (2.0 * R_OUT) + 0.5) * 0.55
ring_rgb = ring_rgb * (1.0 - outer_a[..., None]) + np.array([1.0, 1.0, 1.0], dtype=np.float32) * outer_a[..., None]
# Inner lip darker bottom-right for bevel
inner_lip = cover(np.maximum(sd_circle(CX, CY, R_IN + 10.0), -sd_circle(CX, CY, R_IN + 1.5)))
inner_lip_a = inner_lip * smoothstep(0.40, 0.95, ((xx - CX) + (yy - CY)) / (2.0 * R_OUT) + 0.5) * 0.30
ring_rgb = ring_rgb * (1.0 - inner_lip_a[..., None]) + rgba(4, 36, 110) * inner_lip_a[..., None]
composite(ring_rgb, ring_a)

# 6. Windows logo: four square panes
HALF = 122.0
GAP = 9.0
PANE_R = 14.0
pane_span = HALF - GAP
pane_c = pane_span / 2.0 + GAP / 2.0  # pane center offset

panes = [
    # (ocx, ocy, c_top_left, c_bottom_right)
    (-pane_c, -pane_c, rgba(104, 222, 255), rgba(34, 172, 255)),
    (pane_c, -pane_c, rgba(56, 198, 255), rgba(14, 142, 242)),
    (-pane_c, pane_c, rgba(34, 174, 255), rgba(8, 116, 224)),
    (pane_c, pane_c, rgba(20, 152, 250), rgba(0, 78, 190)),
]

pane_sds = []
pane_alphas = []
for ocx, ocy, c0, c1 in panes:
    sd = sd_round_rect(CX + ocx, CY + ocy, pane_span / 2.0, pane_span / 2.0, PANE_R)
    pane_sds.append(sd)
    pane_alphas.append(cover(sd))

logo_union = np.maximum.reduce(pane_alphas)
# Soft shadow under the panes
logo_shadow = blur(shift(logo_union, 0.0, 6.0), 8.0) * inner_a * 0.24
composite(rgba(8, 44, 120), logo_shadow)

for (ocx, ocy, c0, c1), sd in zip(panes, pane_sds):
    a = cover(sd) * inner_a
    pcx, pcy = CX + ocx, CY + ocy
    rgb = linear_rgb(c0, c1, pcx - pane_span / 2, pcy - pane_span / 2, pcx + pane_span / 2, pcy + pane_span / 2)
    # Subtle glassy sheen across the top of each pane
    sheen = smoothstep(0.55 * pane_span / 2, -0.9 * pane_span / 2, yy - pcy) * 0.10
    rgb = rgb * (1.0 - sheen[..., None]) + np.array([1.0, 1.0, 1.0], dtype=np.float32) * sheen[..., None]
    composite(rgb, a)

# 7. Outer subtle rim stroke for crispness on light/dark backgrounds
edge = np.clip(1.0 - np.abs(union_sd + 1.2) / 1.6, 0.0, 1.0) * 0.35
composite(rgba(255, 255, 255), edge * smoothstep(0.5, 0.1, ((xx - CX) + (yy - CY)) / (2.0 * 700.0) + 0.5))

# Finalize: un-premultiply, convert to straight RGBA
out_a = np.clip(acc_a, 0.0, 1.0)
out_rgb = np.where(out_a[..., None] > 1e-5, acc_rgb / np.maximum(out_a[..., None], 1e-5), 0.0)
out_rgb = np.clip(out_rgb, 0.0, 1.0)
rgba_img = np.dstack([out_rgb, out_a])
arr8 = (rgba_img * 255.0 + 0.5).astype(np.uint8)

master = Image.fromarray(arr8, "RGBA").resize((1024, 1024), Image.Resampling.LANCZOS)
master.save(ASSETS / "winkup-1024.png")

png256 = master.resize((256, 256), Image.Resampling.LANCZOS)
png256.save(ASSETS / "winkup-256.png")
png256.save(UI / "winkup-icon.png")

# Multi-resolution ICO
ico_sizes = [(256, 256), (128, 128), (64, 64), (48, 48), (32, 32), (24, 24), (16, 16)]
master.save(ASSETS / "winkup.ico", format="ICO", sizes=ico_sizes)
print("Icon generated:", ASSETS / "winkup.ico")
