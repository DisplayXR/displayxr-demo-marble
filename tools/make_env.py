"""Build assets/env/studio.hdr from a Poly Haven CC0 HDRI.

Run with Blender (it reads and writes Radiance .hdr):
    /Applications/Blender.app/Contents/MacOS/Blender -b --python tools/make_env.py

Source: Poly Haven "brown_photostudio_04" (bright white photo studio, broad window
light through sheer curtains, no direct sun; the lowest dynamic range of the warm
interiors tried: max / median luminance about 23). Downloaded at 1k (1024x512),
graded slightly warm (R x1.06, B x0.88) and the brightest highlights soft-clipped
at 6x the median so no small intense source survives (those ghost on the display).
"""
import os
import subprocess
import sys

import bpy
import numpy as np

ASSET = "brown_photostudio_04"
URL = "https://dl.polyhaven.org/file/ph-assets/HDRIs/hdr/1k/%s_1k.hdr" % ASSET
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE = os.path.expanduser("~/.cache/displayxr-marble-textures")
OUT = os.path.join(ROOT, "assets", "env", "studio.hdr")

os.makedirs(CACHE, exist_ok=True)
os.makedirs(os.path.dirname(OUT), exist_ok=True)
src = os.path.join(CACHE, os.path.basename(URL))
if not os.path.exists(src):
    subprocess.check_call(["curl", "-sfL", "-A", "texture-fetch/1.0", "-o", src, URL])

im = bpy.data.images.load(src)
w, h = im.size
a = np.array(im.pixels[:], dtype=np.float32).reshape(h, w, 4)
rgb = a[..., :3]
if (w, h) != (1024, 512):
    im.scale(1024, 512)
    w, h = 1024, 512
    a = np.array(im.pixels[:], dtype=np.float32).reshape(h, w, 4)
    rgb = a[..., :3]
rgb = rgb * np.array([1.06, 1.0, 0.88], np.float32)
L = rgb @ np.array([0.2126, 0.7152, 0.0722], np.float32)
med = float(np.median(L))
knee = 6.0 * med
scale = np.where(L > knee, (knee + np.log1p(L - knee)) / np.maximum(L, 1e-6), 1.0)
rgb = rgb * scale[..., None]
out = bpy.data.images.new("studio_env", w, h, float_buffer=True, alpha=False)
px = np.concatenate([rgb, np.ones((h, w, 1), np.float32)], axis=-1)
out.pixels.foreach_set(px.ravel())
out.filepath_raw = OUT
out.file_format = "HDR"
out.save()
L2 = rgb @ np.array([0.2126, 0.7152, 0.0722], np.float32)
print("ENV wrote %s %dx%d median %.3f max %.2f ratio %.1f" % (OUT, w, h, np.median(L2), L2.max(), L2.max() / np.median(L2)))
sys.stdout.flush()
