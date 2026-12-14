#!/usr/bin/env python3
"""Build the material textures in assets/textures/ from Poly Haven CC0 sources.

Needs Python 3 with Pillow and numpy. Downloads (curl, generic user agent, no
personal data) into a cache directory, then crops, makes seamless, colour-grades
and channel-packs:

    python3 tools/make_textures.py [--cache DIR] [--out assets/textures]

Outputs, per contract:
  walnut_*, oak_*, brass_floor_*  1024 px   (8 texels / mm -> one tile = 128 mm)
  brass_*                          512 px   (8 texels / mm -> one tile = 64 mm)
  ball_scuff.png                   512 px   greyscale, procedural

  *_albedo.png  sRGB base colour
  *_normal.png  tangent-space normal, OpenGL convention (+Y up / green up)
  *_orm.png     R occlusion, G roughness, B metallic (linear)

Sources are listed in assets/CREDITS.md. Brass: Poly Haven has no brass or clean
brushed metal, so the brass sets are derived: the low-frequency wear / smudge
variation comes from Poly Haven "blue_metal_plate" (roughness + normal, a
seam-free region), recoloured to brass, with procedural fine scratches and (for
the frame) procedural brushing added on top.
"""
import argparse
import os
import subprocess
import sys

import numpy as np
from PIL import Image

Image.MAX_IMAGE_PIXELS = None
UA = "texture-fetch/1.0"
BASE = "https://dl.polyhaven.org/file/ph-assets/Textures/jpg"

WOODS = {
    # material: (polyhaven id, crop origin in the 8k source (px), grade)
    "walnut": ("black_walnut_veneer_02", (2900, 4300),
               dict(color=(90, 60, 43), contrast=1.35, sat=0.95, floor=(62, 40, 28),
                    rough=(0.30, 0.42), nstrength=0.55, amp_mm=0.18, grain_mix=0.6)),
    "oak": ("red_oak_veneer", (1500, 2200),
            dict(color=(112, 86, 60), contrast=1.25, sat=0.75, floor=(80, 60, 41),
                 rough=(0.33, 0.45), nstrength=0.6, amp_mm=0.22, grain_mix=0.55)),
}
METAL_SRC = "blue_metal_plate"
TEXEL_MM = 0.125    # 8 texels per mm on the model
BRASS_FLOOR_AMP_MM = 0.03
N = 1024
OV = 192            # overlap used for the seamless cross-fade


def fetch(cache, asset, mapname, res):
    fn = "%s_%s_%s.jpg" % (asset, mapname, res)
    path = os.path.join(cache, fn)
    if not os.path.exists(path):
        url = "%s/%s/%s/%s" % (BASE, res, asset, fn)
        print("download", url)
        subprocess.check_call(["curl", "-sfL", "-A", UA, "-o", path, url])
    return path


def load(path):
    return np.asarray(Image.open(path).convert("RGB"), dtype=np.float32) / 255.0


def save(arr, path, mode="RGB"):
    a = np.clip(arr * 255.0 + 0.5, 0, 255).astype(np.uint8)
    Image.fromarray(a if mode == "RGB" else a[..., 0] if a.ndim == 3 else a, mode).save(path, optimize=True)
    print("wrote", path, a.shape[1], "x", a.shape[0])


def seamless(img, n, ov, keep_var=True):
    """img is (n+ov, n+ov, c). Cross-fade the overlap into the opposite edge on both axes."""
    def axis_blend(a, axis):
        a = np.moveaxis(a, axis, 0)
        out = a[:n].copy()
        w = np.linspace(0.0, 1.0, ov, dtype=np.float32)
        w = w * w * (3 - 2 * w)
        w = w.reshape((ov,) + (1,) * (a.ndim - 1))
        A = a[:ov]          # start of the tile
        B = a[n:n + ov]     # continuation past the end: wraps into the start
        blend = w * A + (1 - w) * B
        if keep_var:
            m = 0.5 * (A.mean(axis=0, keepdims=True) + B.mean(axis=0, keepdims=True))
            blend = (blend - m) / np.sqrt(w * w + (1 - w) ** 2) + m
        out[:ov] = blend
        return np.moveaxis(out, 0, axis)
    t = axis_blend(img, 1)          # x
    # rows: need n+ov rows still, so blend columns first on the full height, then rows
    t = axis_blend(t, 0)
    return t


def srgb_to_lin(c):
    return np.where(c <= 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def lin_to_srgb(c):
    c = np.clip(c, 0, 1)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * c ** (1 / 2.4) - 0.055)


def grade_wood(albedo, color, contrast, sat, floor):
    lin = srgb_to_lin(albedo)
    lum = lin @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    rel = lum / lum.mean()
    rel = rel ** contrast
    chroma = lin / np.maximum(lum[..., None], 1e-4)
    chroma = 1 + (chroma - 1) * sat
    target = srgb_to_lin(np.array(color, dtype=np.float32) / 255.0)
    tl = float(target @ np.array([0.2126, 0.7152, 0.0722], dtype=np.float32))
    tchroma = target / tl
    # keep a little of the source's own hue variation (figure), bias to the target hue
    ch = 0.75 * tchroma + 0.25 * chroma * tchroma / chroma.reshape(-1, 3).mean(axis=0)
    out = ch * (tl * rel)[..., None]
    fl = srgb_to_lin(np.array(floor, dtype=np.float32) / 255.0)
    # soft floor: no near-black grain lines (they ghost on the display)
    out = fl + (out - fl) * (out > fl) + (out <= fl) * (out - fl) * 0.25
    out = np.maximum(out, fl * 0.85)
    return lin_to_srgb(out)


def normal_strength(nrm, s):
    v = nrm * 2 - 1
    v[..., 0] *= s
    v[..., 1] *= s
    v /= np.linalg.norm(v, axis=-1, keepdims=True)
    return v * 0.5 + 0.5


def remap(x, lo, hi):
    a, b = np.percentile(x, 2), np.percentile(x, 98)
    t = np.clip((x - a) / max(b - a, 1e-4), 0, 1)
    return lo + t * (hi - lo)


def fetch_png(cache, asset, mapname, res):
    fn = "%s_%s_%s.png" % (asset, mapname, res)
    path = os.path.join(cache, fn)
    if not os.path.exists(path):
        url = "%s/%s/%s/%s" % (BASE.replace("/jpg", "/png"), res, asset, fn)
        print("download", url)
        subprocess.check_call(["curl", "-sfL", "-A", UA, "-o", path, url])
    return path


def save16(h01, path):
    """Greyscale 16-bit PNG from a 0..1 float array."""
    a = np.clip(h01 * 65535.0 + 0.5, 0, 65535).astype(np.uint16)
    Image.fromarray(a).save(path)
    print("wrote", path, a.shape[1], "x", a.shape[0], "(16-bit)")


def normalise_height(h):
    """Mean -> 0, symmetric scale so the 0.5 / 99.5 percentiles land at -1 / +1, soft clip."""
    h = h - h.mean()
    s = max(abs(np.percentile(h, 0.5)), abs(np.percentile(h, 99.5)), 1e-9)
    return np.tanh(h / s * 0.8) / np.tanh(0.8)


def height_normal(hn, amp_mm, max_slope=0.6):
    """Tangent-space normal (OpenGL, +v up) from a [-1,1] height of full range amp_mm."""
    hm = hn * 0.5 * amp_mm                                   # millimetres, +-amp/2
    dx = (np.roll(hm, -1, 1) - np.roll(hm, 1, 1)) / (2 * TEXEL_MM)
    dv = (np.roll(hm, 1, 0) - np.roll(hm, -1, 0)) / (2 * TEXEL_MM)
    g = np.stack([-dx, -dv], -1)
    m = np.linalg.norm(g, axis=-1, keepdims=True)
    g = g * np.minimum(1.0, max_slope / np.maximum(m, 1e-9))    # cap slope: no sparkle
    v = np.concatenate([g, np.ones_like(hm)[..., None]], -1)
    return v / np.linalg.norm(v, axis=-1, keepdims=True)


def whiteout(a, b):
    """Blend two unit tangent normals (Whiteout)."""
    v = np.stack([a[..., 0] + b[..., 0], a[..., 1] + b[..., 1], a[..., 2] * b[..., 2]], -1)
    return v / np.linalg.norm(v, axis=-1, keepdims=True)


def grain_map(lum):
    """Local grain direction from the structure tensor: RG = (cos, sin) of the grain angle
    from +U in texture space (axial, cos >= 0), B = coherence 0..1 (anisotropy strength)."""
    gx = (np.roll(lum, -1, 1) - np.roll(lum, 1, 1)) * 0.5
    gy = (np.roll(lum, 1, 0) - np.roll(lum, -1, 0)) * 0.5     # +v up
    jxx = periodic_blur(gx * gx, 8, 8)
    jyy = periodic_blur(gy * gy, 8, 8)
    jxy = periodic_blur(gx * gy, 8, 8)
    # gradient orientation; grain runs perpendicular to it
    theta = 0.5 * np.arctan2(2 * jxy, jxx - jyy) + np.pi / 2
    c, s_ = np.cos(theta), np.sin(theta)
    flip = c < 0
    c[flip], s_[flip] = -c[flip], -s_[flip]
    coh = np.sqrt((jxx - jyy) ** 2 + 4 * jxy ** 2) / np.maximum(jxx + jyy, 1e-12)
    return np.stack([c * 0.5 + 0.5, s_ * 0.5 + 0.5, np.clip(coh, 0, 1)], -1)


def make_wood(cache, out, name, asset, origin, g):
    diff = fetch(cache, asset, "diff", "8k")
    nor = fetch(cache, asset, "nor_gl", "8k")
    arm = fetch(cache, asset, "arm", "8k")
    disp = fetch_png(cache, asset, "disp", "8k")
    x0, y0 = origin
    box = (x0, y0, x0 + N + OV, y0 + N + OV)
    A = np.asarray(Image.open(diff).convert("RGB").crop(box), dtype=np.float32) / 255
    Nm = np.asarray(Image.open(nor).convert("RGB").crop(box), dtype=np.float32) / 255
    R = np.asarray(Image.open(arm).convert("RGB").crop(box), dtype=np.float32) / 255
    D = np.asarray(Image.open(disp).crop(box), dtype=np.float32) / 65535.0
    A = seamless(A, N, OV)
    Nm = seamless(Nm, N, OV, keep_var=False)
    R = seamless(R, N, OV)
    D = seamless(D[..., None], N, OV)[..., 0]
    alb = grade_wood(A, g["color"], g["contrast"], g["sat"], g["floor"])

    # height: the source displacement is dominated by low- and mid-frequency undulation of
    # the scanned veneer sheet (clouds, not wood structure). High-pass it hard (sigma 0.75 mm
    # across the grain, 3 mm along it) to keep only pores and grain lines, add band-passed
    # albedo (dark latewood lines slightly sunken, as on an oiled open-pore surface), blur
    # 0.7 texel so single-texel pores do not sparkle.
    D_hp = D - periodic_blur(D, 24, 6)
    D_hp = periodic_blur(D_hp, 3.0, 0.6)                      # pores streak along the grain (U)
    lum = srgb_to_lin(A) @ np.array([0.2126, 0.7152, 0.0722], np.float32)
    L_bp = periodic_blur(lum, 3.0, 0.8) - periodic_blur(lum, 40, 12)
    h = (1 - g["grain_mix"]) * normalise_height(D_hp) + g["grain_mix"] * normalise_height(L_bp)
    h = periodic_blur(h, 1.2, 0.8)
    hn = normalise_height(h)                                  # [-1, 1], mean 0
    save16(hn * 0.5 + 0.5, os.path.join(out, name + "_height.png"))

    # normals: crisp relief from the height at the exaggerated amplitude, blended with a
    # softened copy of the source normal (keeps the scanned figure); slope capped.
    n_h = height_normal(hn, 0.6 * g["amp_mm"], max_slope=0.35)
    v = Nm * 2 - 1
    v /= np.linalg.norm(v, axis=-1, keepdims=True)
    n_src = normal_strength(v * 0.5 + 0.5, g["nstrength"] * 0.6) * 2 - 1
    n = whiteout(n_h, n_src)
    save(n * 0.5 + 0.5, os.path.join(out, name + "_normal.png"))

    # oiled open-pore finish: pores rough and occluded, ridges smoother
    cav = np.clip(-hn, 0, 1)                                  # 0 on ridges, 1 deepest pores
    ridge = np.clip(hn, 0, 1)
    src_r = remap(R[..., 1], -0.03, 0.03)                     # a whisper of the scan's variation
    rough = np.clip(0.42 + 0.14 * cav ** 0.8 - 0.05 * ridge + src_r, 0.35, 0.60)
    ao = np.clip(1.0 - 0.45 * cav ** 1.1, 0.55, 1.0)
    orm = np.stack([ao, rough, np.zeros_like(ao)], axis=-1)
    save(orm, os.path.join(out, name + "_orm.png"))
    save(alb, os.path.join(out, name + "_albedo.png"))
    save(grain_map(periodic_blur(lum, 1.5, 1.5)), os.path.join(out, name + "_grain.png"))
    hm = hn * 0.5 * g["amp_mm"]
    print("  %s height: full range %.3f mm, std %.3f mm; rough mean %.3f (ridges %.2f, pores %.2f); ao mean %.3f" % (
        name, g["amp_mm"], hm.std(), rough.mean(), np.percentile(rough, 5), np.percentile(rough, 99), ao.mean()))


# ------------------------------------------------------------------ procedural, periodic helpers
def periodic_blur(a, sx, sy):
    """Gaussian blur with wrap-around (FFT), sigma in px per axis."""
    h, w = a.shape
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.fftfreq(w)[None, :]
    k = np.exp(-2 * (np.pi ** 2) * ((fx * sx) ** 2 + (fy * sy) ** 2))
    return np.real(np.fft.ifft2(np.fft.fft2(a) * k))


def scratches(rng, n, count, len_range, angle_spread=np.pi, base_angle=0.0, width=1.0):
    """Wrapped anti-aliased line scratches on an n x n canvas, value 0..1."""
    img = np.zeros((n, n), np.float32)
    for _ in range(count):
        x, y = rng.uniform(0, n, 2)
        ang = base_angle + rng.uniform(-angle_spread, angle_spread)
        L = rng.uniform(*len_range)
        depth = rng.uniform(0.3, 1.0)
        bend = rng.uniform(-0.0006, 0.0006)
        steps = int(L * 2) + 1
        for s in range(steps):
            t = s / 2.0
            a = ang + bend * t
            px = (x + np.cos(a) * t) % n
            py = (y + np.sin(a) * t) % n
            ix, iy = int(px), int(py)
            fx, fy = px - ix, py - iy
            fade = np.sin(np.pi * s / steps) ** 0.5
            v = depth * fade
            for dx, dy, wgt in ((0, 0, (1 - fx) * (1 - fy)), (1, 0, fx * (1 - fy)),
                                (0, 1, (1 - fx) * fy), (1, 1, fx * fy)):
                j, i = (iy + dy) % n, (ix + dx) % n
                img[j, i] = max(img[j, i], v * wgt * 1.6 * width)
    return np.clip(img, 0, 1)


def height_to_normal(h, strength):
    dx = (np.roll(h, -1, 1) - np.roll(h, 1, 1)) * 0.5
    dv = (np.roll(h, 1, 0) - np.roll(h, -1, 0)) * 0.5   # +v is up (row index goes down)
    v = np.stack([-dx * strength, -dv * strength, np.ones_like(h)], axis=-1)
    v /= np.linalg.norm(v, axis=-1, keepdims=True)
    return v * 0.5 + 0.5


def metal_patina(cache, n, rng):
    """Low-frequency wear from Poly Haven blue_metal_plate roughness, seam-free crop."""
    rp = fetch(cache, METAL_SRC, "rough", "4k")
    im = Image.open(rp).convert("L")
    # the middle panel (x 1250..3150 in the 4k map) has no seam; take a 900 px region, make seamless
    crop = np.asarray(im.crop((1400, 300, 1400 + 900 + 160, 300 + 900 + 160)), np.float32) / 255
    crop = seamless(crop[..., None], 900, 160)[..., 0]
    t = np.asarray(Image.fromarray((crop * 255).astype(np.uint8)).resize((n, n), Image.BICUBIC), np.float32) / 255
    t = periodic_blur(t, 2, 2)
    t = (t - t.mean()) / (t.std() + 1e-6)
    return t


def make_brass(cache, out, name, n, brushed, seed):
    rng = np.random.default_rng(seed)
    pat = metal_patina(cache, n, rng)                   # ~N(0,1), low frequency
    big = periodic_blur(rng.standard_normal((n, n)).astype(np.float32), n / 10, n / 10)
    big = (big - big.mean()) / (big.std() + 1e-6)
    h = np.zeros((n, n), np.float32)
    rough_add = np.zeros((n, n), np.float32)
    if brushed:
        streak = periodic_blur(rng.standard_normal((n, n)).astype(np.float32), 60, 0.6)
        streak = (streak - streak.mean()) / (streak.std() + 1e-6)
        h += streak * 0.12
        rough_add += streak * 0.025
        sc = scratches(rng, n, 120, (12, 60), angle_spread=0.05, base_angle=0.0) * 0.4
        sc2 = scratches(rng, n, 40, (4, 16)) * 0.4
    else:
        sc = scratches(rng, n, 260, (10, 48)) * 0.45
        sc2 = scratches(rng, n, 900, (3, 14), width=0.5) * 0.6
    s_all = np.maximum(sc, sc2 * 0.8)
    s_soft = periodic_blur(s_all, 0.6, 0.6)
    h -= s_soft * 0.6
    # albedo: brass about sRGB (200,160,90) with patina darkening / browning
    base = np.array([200, 160, 90], np.float32) / 255
    patina = np.array([150, 112, 62], np.float32) / 255
    wear = np.clip(0.5 + 0.18 * pat + 0.12 * big, 0, 1)
    patina_amt = np.clip((wear - 0.55) * (0.8 if not brushed else 0.4), 0, 0.30)
    lin = srgb_to_lin(base)[None, None] * (1 - patina_amt[..., None]) + srgb_to_lin(patina)[None, None] * patina_amt[..., None]
    lin *= (1 + 0.04 * big)[..., None]
    lin = lin * (1 + 0.10 * s_soft[..., None])          # scratches catch light: slightly brighter
    alb = lin_to_srgb(lin)
    if brushed:
        rough = 0.30 + 0.03 * pat + rough_add + 0.10 * s_soft
    else:
        rough = 0.36 + 0.05 * pat + 0.12 * patina_amt + 0.14 * s_soft
    rough = np.clip(rough, 0.22, 0.65)
    metal = np.clip(1.0 - patina_amt * 0.3, 0.85, 1.0)
    ao = np.clip(1.0 - 0.25 * s_soft, 0.7, 1.0)
    nrm = height_to_normal(h, 0.6 if brushed else 0.7)
    if not brushed:
        save16(normalise_height(h) * 0.5 + 0.5, os.path.join(out, name + "_height.png"))
    save(alb, os.path.join(out, name + "_albedo.png"))
    save(nrm, os.path.join(out, name + "_normal.png"))
    save(np.stack([ao, rough, metal], -1), os.path.join(out, name + "_orm.png"))


def make_ball_scuff(out, n=512, seed=7):
    """Greyscale roughness / scuff for the chrome ball: equirect UV, seam at v = 0.5."""
    rng = np.random.default_rng(seed)
    base = 0.06 + 0.015 * periodic_blur(rng.standard_normal((n, n)).astype(np.float32), 12, 12) / 0.05
    sc = scratches(rng, n, 260, (6, 40), width=0.6)
    sc = periodic_blur(sc, 0.4, 0.4)
    # fewer scratches toward the poles (equirect stretching)
    v = np.linspace(-1, 1, n)[:, None]
    sc *= np.cos(v * np.pi / 2) ** 0.5
    seam = np.exp(-((np.arange(n)[:, None] - n / 2 + 0.5) ** 2) / (2 * 0.9 ** 2)) * 0.10
    seam = seam * (0.8 + 0.2 * np.cos(np.linspace(0, 8 * np.pi, n))[None, :])
    img = np.clip(base + 0.30 * sc + seam, 0, 1)
    a = np.clip(img * 255 + 0.5, 0, 255).astype(np.uint8)
    Image.fromarray(a, "L").save(os.path.join(out, "ball_scuff.png"), optimize=True)
    print("wrote", os.path.join(out, "ball_scuff.png"), n, "x", n, "mean", round(float(img.mean()), 3))


def main():
    ap = argparse.ArgumentParser()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    ap.add_argument("--cache", default=os.path.expanduser("~/.cache/displayxr-marble-textures"))
    ap.add_argument("--out", default=os.path.join(root, "assets", "textures"))
    ap.add_argument("--only", nargs="*")
    a = ap.parse_args()
    os.makedirs(a.cache, exist_ok=True)
    os.makedirs(a.out, exist_ok=True)
    want = set(a.only or ["walnut", "oak", "brass_floor", "brass", "ball"])
    for name, (asset, origin, g) in WOODS.items():
        if name in want:
            make_wood(a.cache, a.out, name, asset, origin, g)
    if "brass_floor" in want:
        make_brass(a.cache, a.out, "brass_floor", 1024, brushed=False, seed=11)
    if "brass" in want:
        make_brass(a.cache, a.out, "brass", 512, brushed=True, seed=12)
    if "ball" in want:
        make_ball_scuff(a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
