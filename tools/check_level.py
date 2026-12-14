#!/usr/bin/env python3
"""Validate a DisplayXR Marble level against docs/CONTRACT.md.

Python 3 standard library only.

    python3 tools/check_level.py levels/*.json            # validate
    python3 tools/check_level.py --map levels/first_drop.json   # + ASCII map per deck
    python3 tools/check_level.py --min-corridor 1.4 levels/long_way_down.json

What it checks
  * schema: required keys, types, kinds, materials, ids, hole->solid references
  * geometry: solids inside the interior and below the lid, min < max, holes inside
    their solid, holes big enough for the ball to pass, gems / exit inside the box
  * the ball start rests on a support surface (a deck / floor top or the implied
    floor) and does not intersect any solid
  * reachability: a flood fill of ball-centre positions on every support level,
    with drops through holes and off deck edges. Drops are one-way, so a run is a
    chain of connected regions; the level is solvable when one chain collects every
    gem and ends at the exit. Gems that are only reachable after a drop that
    skips others are reported.
  * corridor width: the widest ball that can still solve the level (binary search
    on the clearance radius). Warns when the required route is narrower than
    --min-corridor ball diameters (default 1.6).

Exit status: 0 when there are no errors (warnings allowed), 1 otherwise.
"""
import argparse
import json
import math
import sys
from collections import deque

KINDS = {"deck", "wall", "floor", "frame"}
MATERIALS = {"walnut", "oak", "brass", "brass_floor"}
CELL = 0.0005          # grid step, metres
EPS = 1e-6


class Report:
    def __init__(self):
        self.errors = []
        self.warnings = []
        self.info = []

    def err(self, m):
        self.errors.append(m)

    def warn(self, m):
        self.warnings.append(m)

    def note(self, m):
        self.info.append(m)


def is_num(v):
    return isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)


def is_vec(v, n):
    return isinstance(v, list) and len(v) == n and all(is_num(x) for x in v)


# ---------------------------------------------------------------- schema
def check_schema(L, R):
    for k in ("name", "interior", "floor_z", "lid_z", "ball", "solids", "holes", "gems", "exit"):
        if k not in L:
            R.err("missing key '%s'" % k)
    if R.errors:
        return False
    if not isinstance(L["name"], str) or not L["name"]:
        R.err("name must be a non-empty string")
    it = L["interior"]
    if not (isinstance(it, dict) and is_num(it.get("width")) and is_num(it.get("height"))
            and it["width"] > 0 and it["height"] > 0):
        R.err("interior must be {width, height} > 0")
    for k in ("floor_z", "lid_z"):
        if not is_num(L[k]):
            R.err("%s must be a number" % k)
    b = L["ball"]
    if not (isinstance(b, dict) and is_num(b.get("radius")) and b["radius"] > 0 and is_vec(b.get("start"), 3)):
        R.err("ball must be {radius > 0, start [x,y,z]}")
    ids = set()
    if not isinstance(L["solids"], list):
        R.err("solids must be a list")
    else:
        for i, s in enumerate(L["solids"]):
            tag = "solid[%d]" % i
            if not isinstance(s, dict):
                R.err(tag + " not an object")
                continue
            sid = s.get("id")
            if not isinstance(sid, str) or not sid:
                R.err(tag + " needs a string id")
            elif sid in ids:
                R.err("duplicate solid id '%s'" % sid)
            else:
                ids.add(sid)
            if s.get("kind") not in KINDS:
                R.err("%s kind '%s' not in %s" % (sid or tag, s.get("kind"), sorted(KINDS)))
            if s.get("material") not in MATERIALS:
                R.err("%s material '%s' not in %s" % (sid or tag, s.get("material"), sorted(MATERIALS)))
            if not (is_vec(s.get("min"), 3) and is_vec(s.get("max"), 3)):
                R.err("%s needs min/max [x,y,z]" % (sid or tag))
            elif any(s["min"][a] >= s["max"][a] for a in range(3)):
                R.err("%s min must be < max on every axis" % sid)
    if not isinstance(L["holes"], list):
        R.err("holes must be a list")
    else:
        for i, h in enumerate(L["holes"]):
            tag = "hole[%d]" % i
            if not isinstance(h, dict):
                R.err(tag + " not an object")
                continue
            if h.get("solid") not in ids:
                R.err("%s references unknown solid '%s'" % (tag, h.get("solid")))
            if h.get("shape") == "circle":
                if not (is_vec(h.get("center"), 2) and is_num(h.get("radius")) and h["radius"] > 0):
                    R.err(tag + " circle needs center [x,y] and radius > 0")
            elif h.get("shape") == "rect":
                if not (is_vec(h.get("min"), 2) and is_vec(h.get("max"), 2)):
                    R.err(tag + " rect needs min/max [x,y]")
                elif h["min"][0] >= h["max"][0] or h["min"][1] >= h["max"][1]:
                    R.err(tag + " rect min must be < max")
            else:
                R.err("%s shape '%s' must be circle or rect" % (tag, h.get("shape")))
    if not isinstance(L["gems"], list):
        R.err("gems must be a list")
    else:
        gids = set()
        for i, g in enumerate(L["gems"]):
            if not (isinstance(g, dict) and isinstance(g.get("id"), str) and is_vec(g.get("pos"), 3)
                    and is_num(g.get("radius")) and g["radius"] > 0):
                R.err("gem[%d] needs id, pos [x,y,z], radius > 0" % i)
            elif g["id"] in gids:
                R.err("duplicate gem id '%s'" % g["id"])
            else:
                gids.add(g["id"])
    e = L["exit"]
    if not (isinstance(e, dict) and is_vec(e.get("pos"), 3) and is_num(e.get("radius")) and e["radius"] > 0):
        R.err("exit needs pos [x,y,z] and radius > 0")
    return not R.errors


# ---------------------------------------------------------------- geometry
def hole_contains(h, x, y):
    if h["shape"] == "circle":
        cx, cy = h["center"]
        return (x - cx) ** 2 + (y - cy) ** 2 < h["radius"] ** 2
    return h["min"][0] < x < h["max"][0] and h["min"][1] < y < h["max"][1]


def hole_passable(h, r):
    if h["shape"] == "circle":
        return h["radius"] > r
    return (h["max"][0] - h["min"][0]) > 2 * r and (h["max"][1] - h["min"][1]) > 2 * r


def check_geometry(L, R):
    W, H = L["interior"]["width"], L["interior"]["height"]
    fz, lz = L["floor_z"], L["lid_z"]
    r = L["ball"]["radius"]
    if lz <= fz:
        R.err("lid_z must be above floor_z")
    if lz - fz < 2 * r:
        R.err("box depth smaller than the ball")
    solids = {s["id"]: s for s in L["solids"]}
    for s in L["solids"]:
        mn, mx = s["min"], s["max"]
        if mn[0] < -W / 2 - EPS or mx[0] > W / 2 + EPS or mn[1] < -H / 2 - EPS or mx[1] > H / 2 + EPS:
            R.err("%s extends outside the interior (x +-%.4f, y +-%.4f)" % (s["id"], W / 2, H / 2))
        if mn[2] < fz - EPS:
            R.err("%s goes below floor_z" % s["id"])
        if mx[2] > lz + EPS:
            R.err("%s goes above lid_z" % s["id"])
        thick = min(mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2])
        if s["kind"] in ("deck", "wall") and thick < 0.003 - EPS:
            R.warn("%s is %.1f mm thick (art direction wants >= 3 mm)" % (s["id"], thick * 1000))
    for i, h in enumerate(L["holes"]):
        s = solids[h["solid"]]
        if h["shape"] == "circle":
            cx, cy = h["center"]
            rr = h["radius"]
            bb = (cx - rr, cy - rr, cx + rr, cy + rr)
        else:
            bb = (h["min"][0], h["min"][1], h["max"][0], h["max"][1])
        if bb[0] < s["min"][0] - EPS or bb[1] < s["min"][1] - EPS or bb[2] > s["max"][0] + EPS or bb[3] > s["max"][1] + EPS:
            R.err("hole[%d] is not inside its solid %s" % (i, s["id"]))
        if not hole_passable(h, r):
            R.warn("hole[%d] in %s is too small for the ball to drop through (it is only a dip)" % (i, s["id"]))
        # walls standing on a hole
        for w in L["solids"]:
            if w is s or w["min"][2] < s["max"][2] - EPS:
                continue
            if abs(w["min"][2] - s["max"][2]) > EPS:
                continue
            if bb[0] < w["max"][0] and bb[2] > w["min"][0] and bb[1] < w["max"][1] and bb[3] > w["min"][1]:
                R.warn("hole[%d] cuts under %s, which stands on %s" % (i, w["id"], s["id"]))
    for g in L["gems"]:
        x, y, z = g["pos"]
        if abs(x) > W / 2 or abs(y) > H / 2 or z < fz or z > lz:
            R.err("gem %s is outside the box" % g["id"])
    x, y, z = L["exit"]["pos"]
    if abs(x) > W / 2 or abs(y) > H / 2 or z < fz - EPS or z > lz:
        R.err("exit is outside the box")


# ---------------------------------------------------------------- reachability
class Grid:
    def __init__(self, L):
        self.W = L["interior"]["width"]
        self.H = L["interior"]["height"]
        self.nx = int(round(self.W / CELL))
        self.ny = int(round(self.H / CELL))

    def xy(self, i, j):
        return (-self.W / 2 + (i + 0.5) * CELL, -self.H / 2 + (j + 0.5) * CELL)

    def ij(self, x, y):
        return (min(self.nx - 1, max(0, int((x + self.W / 2) / CELL))),
                min(self.ny - 1, max(0, int((y + self.H / 2) / CELL))))


def support_heights(L):
    hs = {round(L["floor_z"], 7)}
    for s in L["solids"]:
        if s["kind"] in ("deck", "floor"):
            hs.add(round(s["max"][2], 7))
    return sorted(hs, reverse=True)


def build_level(L, G, h, rc):
    """Free / supported masks for ball centres resting on height h with clearance rc."""
    r = L["ball"]["radius"]
    zc = h + r
    nx, ny = G.nx, G.ny
    free = bytearray(nx * ny)
    # frame: centre at least rc from the interior walls
    for j in range(ny):
        for i in range(nx):
            x, y = G.xy(i, j)
            if abs(x) <= G.W / 2 - rc and abs(y) <= G.H / 2 - rc:
                free[j * nx + i] = 1
    if zc + r > L["lid_z"] + EPS:
        return None
    obstacles = [s for s in L["solids"]
                 if s["min"][2] < zc + r - EPS and s["max"][2] > h + EPS]
    for s in obstacles:
        i0, j0 = G.ij(s["min"][0] - rc, s["min"][1] - rc)
        i1, j1 = G.ij(s["max"][0] + rc, s["max"][1] + rc)
        holes = [hh for hh in L["holes"] if hh["solid"] == s["id"]]
        for j in range(j0, j1 + 1):
            for i in range(i0, i1 + 1):
                k = j * nx + i
                if not free[k]:
                    continue
                x, y = G.xy(i, j)
                dx = max(s["min"][0] - x, 0.0, x - s["max"][0])
                dy = max(s["min"][1] - y, 0.0, y - s["max"][1])
                if dx * dx + dy * dy < rc * rc - 1e-12:
                    # a hole through an obstacle (e.g. a deck the ball is under) does not free space
                    free[k] = 0
    sup = bytearray(nx * ny)
    if abs(h - L["floor_z"]) < EPS:
        for k in range(nx * ny):
            sup[k] = 1
    for s in L["solids"]:
        if s["kind"] not in ("deck", "floor") or abs(s["max"][2] - h) > EPS:
            continue
        holes = [hh for hh in L["holes"] if hh["solid"] == s["id"] and hole_passable(hh, r)]
        i0, j0 = G.ij(s["min"][0], s["min"][1])
        i1, j1 = G.ij(s["max"][0], s["max"][1])
        for j in range(j0, j1 + 1):
            for i in range(i0, i1 + 1):
                x, y = G.xy(i, j)
                if not (s["min"][0] <= x <= s["max"][0] and s["min"][1] <= y <= s["max"][1]):
                    continue
                if any(hole_contains(hh, x, y) for hh in holes):
                    continue
                sup[j * nx + i] = 1
    return free, sup


def analyse(L, rc, want_maps=False):
    """Returns dict with solvable flag, components, gem/exit reach and maps."""
    r = L["ball"]["radius"]
    G = Grid(L)
    nx, ny = G.nx, G.ny
    hs = support_heights(L)
    levels = {}
    for h in hs:
        lv = build_level(L, G, h, rc)
        if lv is not None:
            levels[h] = lv
    sx, sy, sz = L["ball"]["start"]
    h0 = round(sz, 7)
    res = {"ok_start": False, "levels": levels, "grid": G, "hs": hs}
    if h0 not in levels:
        res["start_err"] = "ball start z=%.4f is not on a support surface (supports: %s)" % (
            sz, ", ".join("%.4f" % h for h in hs))
        return res
    free, sup = levels[h0]
    si, sj = G.ij(sx, sy)
    k0 = sj * nx + si
    if not sup[k0]:
        res["start_err"] = "ball start is not supported (over a hole or off a deck)"
        return res
    if not free[k0] and rc > r + EPS:
        # width probe: a fatter ball starts at the nearest spot it fits
        best = None
        rr = int(3 * rc / CELL)
        for dj in range(-rr, rr + 1):
            for di in range(-rr, rr + 1):
                ii, jj = si + di, sj + dj
                if 0 <= ii < nx and 0 <= jj < ny:
                    kk = jj * nx + ii
                    if free[kk] and sup[kk] and (best is None or di * di + dj * dj < best[0]):
                        best = (di * di + dj * dj, kk)
        if best:
            k0 = best[1]
    if not free[k0]:
        res["start_err"] = "ball start intersects a solid or the frame (clearance %.1f mm)" % (rc * 1000)
        return res
    res["ok_start"] = True

    def land(h_from, i, j):
        """Ball falls from level h_from at cell (i,j): first lower level supporting it."""
        x, y = G.xy(i, j)
        for h in hs:
            if h >= h_from - EPS or h not in levels:
                continue
            f, s = levels[h]
            k = j * nx + i
            if s[k]:
                if f[k]:
                    return h, k
                # snap to the nearest free cell within one ball radius
                best = None
                rr = int(r / CELL) + 1
                for dj in range(-rr, rr + 1):
                    for di in range(-rr, rr + 1):
                        ii, jj = i + di, j + dj
                        if 0 <= ii < nx and 0 <= jj < ny:
                            kk = jj * nx + ii
                            if f[kk] and s[kk]:
                                d = di * di + dj * dj
                                if best is None or d < best[0]:
                                    best = (d, kk)
                return (h, best[1]) if best else (h, None)
        return None, None

    # components: flood fill on each level; drops create edges
    comp_of = {}
    comps = []          # each: dict(h, cells:set, drops:set of comp ids)
    def flood(h, k_start):
        f, s = levels[h]
        cid = len(comps)
        comps.append({"h": h, "cells": [], "drop_cells": [], "edges": set()})
        q = deque([k_start])
        comp_of[(h, k_start)] = cid
        while q:
            k = q.popleft()
            comps[cid]["cells"].append(k)
            if not s[k]:
                comps[cid]["drop_cells"].append(k)
                continue          # unsupported: the ball falls, no further rolling here
            j, i = divmod(k, nx)
            for di, dj in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                ii, jj = i + di, j + dj
                if 0 <= ii < nx and 0 <= jj < ny:
                    kk = jj * nx + ii
                    if f[kk] and (h, kk) not in comp_of:
                        comp_of[(h, kk)] = cid
                        q.append(kk)
        return cid

    root = flood(h0, k0)
    work = [root]
    bad_landings = 0
    while work:
        cid = work.pop()
        h = comps[cid]["h"]
        for k in comps[cid]["drop_cells"]:
            j, i = divmod(k, nx)
            hl, kl = land(h, i, j)
            if hl is None:
                continue
            if kl is None:
                bad_landings += 1
                continue
            if (hl, kl) in comp_of:
                comps[cid]["edges"].add(comp_of[(hl, kl)])
            else:
                nc = flood(hl, kl)
                comps[cid]["edges"].add(nc)
                work.append(nc)
    res["comps"] = comps
    res["bad_landings"] = bad_landings

    # gems / exit per component
    gem_in = {}
    for g in L["gems"]:
        gx, gy, gz = g["pos"]
        reach = r + g["radius"]
        hits = set()
        for cid, c in enumerate(comps):
            zc = c["h"] + r
            dz = gz - zc
            if abs(dz) > reach:
                continue
            rh = math.sqrt(reach * reach - dz * dz)
            for k in c["cells"]:
                j, i = divmod(k, nx)
                x, y = G.xy(i, j)
                if (x - gx) ** 2 + (y - gy) ** 2 <= rh * rh:
                    hits.add(cid)
                    break
        gem_in[g["id"]] = hits
    ex, ey, ez = L["exit"]["pos"]
    er = L["exit"]["radius"]
    exit_in = set()
    for cid, c in enumerate(comps):
        if abs(c["h"] - ez) > 0.001:
            continue
        for k in c["cells"]:
            j, i = divmod(k, nx)
            x, y = G.xy(i, j)
            if (x - ex) ** 2 + (y - ey) ** 2 <= er * er:
                exit_in.add(cid)
                break
    res["gem_in"] = gem_in
    res["exit_in"] = exit_in

    # best chain: DFS over the DAG maximising gems, must end at an exit component
    all_gems = set(gem_in)
    best = {"route": None, "gems": set()}
    def dfs(cid, path, got):
        got = got | {g for g, cs in gem_in.items() if cid in cs}
        path = path + [cid]
        if cid in exit_in and len(got) > len(best["gems"]) or (cid in exit_in and best["route"] is None):
            best["route"], best["gems"] = path, got
        for n in comps[cid]["edges"]:
            dfs(n, path, got)
    dfs(root, [], set())
    res["route"] = best["route"]
    res["route_gems"] = best["gems"]
    res["solvable"] = best["route"] is not None and best["gems"] == all_gems
    return res


def ascii_maps(L, res):
    G = res["grid"]
    nx = G.nx
    step = 4        # 2 mm per character
    reach = {}
    for cid, c in enumerate(res.get("comps", [])):
        for k in c["cells"]:
            reach[(c["h"], k)] = cid
    out = []
    for h in res["hs"]:
        if h not in res["levels"]:
            continue
        free, sup = res["levels"][h]
        r = L["ball"]["radius"]
        zc = h + r
        out.append("level z=%.4f (ball centre z=%.4f)   # solid  o hole/no support  . reachable  S start  G gem  E exit" % (h, zc))
        for j in range(G.ny - 1, -1, -step):
            row = []
            for i in range(0, nx, step):
                x, y = G.xy(i, j)
                k = j * nx + i
                ch = " "
                inside = any(s["min"][0] <= x <= s["max"][0] and s["min"][1] <= y <= s["max"][1]
                             and s["min"][2] < zc + r and s["max"][2] > h + EPS for s in L["solids"])
                if inside:
                    ch = "#"
                elif not sup[k]:
                    ch = "o"
                elif (h, k) in reach:
                    ch = "."
                row.append(ch)
            out.append("|" + "".join(row) + "|")
        def put(x, y, c):
            i, j = G.ij(x, y)
            col = i // step
            line = (G.ny - 1 - j) // step
            idx = len(out) - ((G.ny + step - 1) // step) + line
            if 0 <= idx < len(out):
                s = out[idx]
                out[idx] = s[:col + 1] + c + s[col + 2:]
        sx, sy, sz = L["ball"]["start"]
        if abs(sz - h) < EPS:
            put(sx, sy, "S")
        for g in L["gems"]:
            if h < g["pos"][2] < h + 2 * r + g["radius"]:
                put(g["pos"][0], g["pos"][1], "G")
        ex, ey, ez = L["exit"]["pos"]
        if abs(ez - h) < 0.001:
            put(ex, ey, "E")
        out.append("")
    return "\n".join(out)


def check_file(path, min_corridor, show_map):
    R = Report()
    try:
        with open(path, "r", encoding="utf-8") as f:
            L = json.load(f)
    except (OSError, ValueError) as e:
        R.err("cannot read JSON: %s" % e)
        return R, None
    if not isinstance(L, dict):
        R.err("top level must be an object")
        return R, None
    if not check_schema(L, R):
        return R, None
    check_geometry(L, R)
    r = L["ball"]["radius"]
    # gem heights: a gem must sit within reach of a ball resting on some support
    hs = support_heights(L)
    for g in L["gems"]:
        gz, gr = g["pos"][2], g["radius"]
        if not any(h - gr < gz < h + 2 * r + gr for h in hs):
            R.err("gem %s at z=%.4f is not at a height a resting ball can touch" % (g["id"], gz))
    if not any(abs(L["exit"]["pos"][2] - h) < 0.001 for h in hs):
        R.err("exit z=%.4f is not on a support surface" % L["exit"]["pos"][2])

    res = analyse(L, r)
    if not res["ok_start"]:
        R.err(res["start_err"])
        return R, (ascii_maps(L, res) if show_map else None)
    if res["bad_landings"]:
        R.warn("%d drop cells land on top of an obstacle with no free spot nearby" % res["bad_landings"])
    for gid, cs in res["gem_in"].items():
        if not cs:
            R.err("gem %s is unreachable" % gid)
    if not res["exit_in"]:
        R.err("exit is unreachable")
    if res["route"] is not None and not res["solvable"]:
        missing = set(res["gem_in"]) - res["route_gems"]
        R.err("no single run collects every gem and reaches the exit (best run misses %s)" % ", ".join(sorted(missing)))
    if res["solvable"]:
        lv = ["z=%.4f" % res["comps"][c]["h"] for c in res["route"]]
        R.note("solvable: route through %d region(s): %s" % (len(lv), " -> ".join(lv)))
        # trap report: reachable components that are dead ends for a full run
        traps = 0
        for cid, c in enumerate(res["comps"]):
            if cid not in res["route"]:
                traps += 1
        if traps:
            R.note("%d region(s) off the winning route (a drop there forfeits gems or the exit: restart)" % traps)
        # corridor width: largest clearance radius that still solves
        lo, hi = r, 3.0 * r
        if analyse(L, hi).get("solvable"):
            lo = hi
        else:
            for _ in range(9):
                mid = 0.5 * (lo + hi)
                if analyse(L, mid).get("solvable"):
                    lo = mid
                else:
                    hi = mid
        width_d = (2 * lo) / (2 * r)
        R.note("narrowest passage on the best route: %.1f mm = %.2f ball diameters" % (2 * lo * 1000, width_d))
        if width_d < min_corridor - 1e-3:
            R.warn("route needs a passage of %.2f ball diameters (< %.2f)" % (width_d, min_corridor))
    m = ascii_maps(L, res) if show_map else None
    return R, m


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("levels", nargs="+")
    ap.add_argument("--min-corridor", type=float, default=1.6,
                    help="warn when the route needs a passage narrower than this many ball diameters")
    ap.add_argument("--map", action="store_true", help="print an ASCII map of every deck level")
    a = ap.parse_args()
    bad = 0
    for p in a.levels:
        R, m = check_file(p, a.min_corridor, a.map)
        status = "FAIL" if R.errors else ("OK (with warnings)" if R.warnings else "OK")
        print("== %s: %s" % (p, status))
        for e in R.errors:
            print("  ERROR   " + e)
        for w in R.warnings:
            print("  WARNING " + w)
        for n in R.info:
            print("  info    " + n)
        if m:
            print(m)
        bad += bool(R.errors)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
