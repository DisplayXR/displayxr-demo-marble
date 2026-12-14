"""Fill lightmap texels that a triangle samples but the bake never wrote.

Why: Cycles bakes a texel only when its centre falls inside a triangle. A long, thin
triangle (a bevel segment along a hole edge is ~0.2 mm wide, under one texel at 1024 px)
can miss every texel centre along part of its length. Those texels stay at the cleared
value 0, and the GPU's bilinear filter reads them as a black wedge on the bevel. The bake
margin cannot help: it only extends texels that were baked.

What: for every triangle, find the texels its bilinear footprint reads (centre within one
texel of the triangle in UV space). Any of those still exactly 0 gets the lighting of the
triangle's own corners, interpolated at the closest point of the triangle. A corner's value
is the mean of the baked texels read at that corner by every triangle sharing the corner's
3D position (so a bevel sliver borrows from the deck top and the hole wall it joins). Corners
with no baked sample anywhere (faces buried inside another solid) take their neighbours'.

Pure numpy, no Blender: build_level.py calls it on the float bake, and it can be run on a
decoded lightmap for checks. Rows of `px` must follow the same v convention as `uv`.
"""
import numpy as np


def _closest_bary(px, py, a, b, c):
    """Barycentrics of the closest point of triangle abc to each (px, py); also the distance."""
    p = np.stack([px, py], -1).astype(np.float64)
    best_d = np.full(p.shape[:-1], np.inf)
    best_w = np.zeros(p.shape[:-1] + (3,))
    v0, v1 = b - a, c - a
    d00, d01, d11 = v0 @ v0, v0 @ v1, v1 @ v1
    den = d00 * d11 - d01 * d01
    if abs(den) > 1e-18:
        v2 = p - a
        d20, d21 = v2 @ v0, v2 @ v1
        v = (d11 * d20 - d01 * d21) / den
        w = (d00 * d21 - d01 * d20) / den
        u = 1.0 - v - w
        inside = (u >= 0) & (v >= 0) & (w >= 0)
        best_d = np.where(inside, 0.0, best_d)
        best_w = np.where(inside[..., None], np.stack([u, v, w], -1), best_w)
    for (i, j, P0, P1) in ((0, 1, a, b), (1, 2, b, c), (2, 0, c, a)):
        e = P1 - P0
        ee = e @ e
        t = np.clip(((p - P0) @ e) / ee, 0, 1) if ee > 1e-18 else np.zeros(p.shape[:-1])
        q = P0 + t[..., None] * e
        d = np.linalg.norm(p - q, axis=-1)
        wv = np.zeros(p.shape[:-1] + (3,))
        wv[..., i] = 1 - t
        wv[..., j] = t
        better = d < best_d
        best_d = np.where(better, d, best_d)
        best_w = np.where(better[..., None], wv, best_w)
    return best_w, best_d


def _sample_baked(px, baked, x, y):
    """Bilinear sample using baked texels only; returns (value, ok)."""
    H, W = baked.shape
    x0, y0 = int(np.floor(x - 0.5)), int(np.floor(y - 0.5))
    acc = np.zeros(px.shape[-1])
    wsum = 0.0
    for dy in (0, 1):
        for dx in (0, 1):
            xi, yi = x0 + dx, y0 + dy
            if 0 <= xi < W and 0 <= yi < H and baked[yi, xi]:
                w = (1 - abs(x - 0.5 - xi)) * (1 - abs(y - 0.5 - yi))
                w = max(w, 1e-3)
                acc += w * px[yi, xi]
                wsum += w
    if wsum == 0:
        return acc, False
    return acc / wsum, True


def fill_unbaked(px, uv, vid, reach=1.0):
    """px: (H, W, C) float lightmap, modified in place. uv: (T, 3, 2) lightmap UVs in [0, 1].
    vid: (T, 3) ids of welded 3D vertices. Returns the number of texels filled."""
    H, W, C = px.shape
    baked = np.any(px != 0.0, axis=-1)
    T = len(uv)
    P = uv * np.array([W, H], np.float64)              # texel space; centres at k + 0.5
    nv = int(vid.max()) + 1
    vsum = np.zeros((nv, C))
    vcnt = np.zeros(nv)
    for t in range(T):
        for k in range(3):
            val, ok = _sample_baked(px, baked, P[t, k, 0], P[t, k, 1])
            if ok:
                vsum[vid[t, k]] += val
                vcnt[vid[t, k]] += 1
    have = vcnt > 0
    vval = np.zeros((nv, C))
    vval[have] = vsum[have] / vcnt[have, None]
    # vertices with nothing baked around them: average of their mesh neighbours, repeated
    nbr = [[] for _ in range(nv)]
    for t in range(T):
        a, b, c = vid[t]
        nbr[a] += [b, c]
        nbr[b] += [a, c]
        nbr[c] += [a, b]
    for _ in range(64):
        todo = np.where(~have)[0]
        if len(todo) == 0:
            break
        newly = []
        for v in todo:
            ns = [n for n in nbr[v] if have[n]]
            if ns:
                vval[v] = vval[ns].mean(0)
                newly.append(v)
        if not newly:
            break
        have[newly] = True
    filled = 0
    for t in range(T):
        a, b, c = P[t]
        x0 = max(0, int(np.floor(min(a[0], b[0], c[0]) - reach - 0.5)))
        x1 = min(W - 1, int(np.ceil(max(a[0], b[0], c[0]) + reach - 0.5)))
        y0 = max(0, int(np.floor(min(a[1], b[1], c[1]) - reach - 0.5)))
        y1 = min(H - 1, int(np.ceil(max(a[1], b[1], c[1]) + reach - 0.5)))
        if x1 < x0 or y1 < y0:
            continue
        sub = baked[y0:y1 + 1, x0:x1 + 1]
        if sub.all():
            continue
        ys, xs = np.mgrid[y0:y1 + 1, x0:x1 + 1]
        wts, d = _closest_bary(xs + 0.5, ys + 0.5, a, b, c)
        need = (d <= reach) & ~sub
        if not need.any():
            continue
        val = wts[need] @ vval[vid[t]]
        px[ys[need], xs[need]] = np.maximum(val, 1e-6)
        baked[ys[need], xs[need]] = True
        filled += int(need.sum())
    return filled
