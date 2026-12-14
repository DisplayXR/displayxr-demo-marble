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
  * lift pads (optional `lifts`, CONTRACT "Lift pads"): each pad lies on the floor inside
    the interior and clear of walls; a hole lies above it with ball radius + 1 mm clearance
    around the vertical path; `to` is on a deck top at least ball radius + 2 mm from any
    hole, edge or wall; the ballistic arc (from the pad centre and from 8 points on the pad
    rim) keeps 1 mm from every solid and hole rim and stays under the lid; the ball's
    centre peaks at lid_z - 2r - 1 mm. These mirror core/'s load_level (docs/core.md),
    which is the final authority.
    Lifts are not used to decide solvability (a level must be solvable without them); they
    are added to the region graph to report which regions can get back to the start.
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
    if "lifts" in L:
        if not isinstance(L["lifts"], list):
            R.err("lifts must be a list")
        else:
            lids = set()
            for i, lf in enumerate(L["lifts"]):
                if not (isinstance(lf, dict) and isinstance(lf.get("id"), str) and lf["id"]
                        and is_vec(lf.get("pos"), 2) and is_vec(lf.get("to"), 2)
                        and is_num(lf.get("radius")) and lf["radius"] > 0):
                    R.err("lift[%d] needs id, pos [x,y], radius > 0, to [x,y]" % i)
                elif lf["id"] in lids:
                    R.err("duplicate lift id '%s'" % lf["id"])
                else:
                    lids.add(lf["id"])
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



# ---------------------------------------------------------------- lift pads
LIFT_HOLE_CLEAR = 0.001     # contract: ball radius + 1 mm around the vertical path
LIFT_TO_CLEAR = 0.002       # contract: `to` at least ball radius + 2 mm from holes / edges
LIFT_ARC_MARGIN = 0.001     # core Tuning.lift_clearance: the arc keeps 1 mm from rims and walls
LIFT_LID_MARGIN = 0.001     # core Tuning.lift_lid_margin: apex of the CENTRE <= lid_z - 2r - 1 mm
LIFT_RUNOUT_WARN = 0.010    # warn when the ball lands this close to something ahead
G_NOM = 9.81


def rect_dist(x, y, mn, mx):
    dx = max(mn[0] - x, 0.0, x - mx[0])
    dy = max(mn[1] - y, 0.0, y - mx[1])
    return math.hypot(dx, dy)


def disc_in_hole(h, x, y, rad):
    if h["shape"] == "circle":
        return math.hypot(x - h["center"][0], y - h["center"][1]) + rad <= h["radius"] + 1e-9
    return (x - rad >= h["min"][0] - 1e-9 and x + rad <= h["max"][0] + 1e-9
            and y - rad >= h["min"][1] - 1e-9 and y + rad <= h["max"][1] + 1e-9)


def disc_hits_hole(h, x, y, rad):
    if h["shape"] == "circle":
        return math.hypot(x - h["center"][0], y - h["center"][1]) < h["radius"] + rad
    return rect_dist(x, y, h["min"], h["max"]) < rad


def disc_hits_footprint(s, holes, x, y, rad):
    """Does the disc touch the solid's footprint (its rect minus its holes)?"""
    if rad <= 0 or rect_dist(x, y, s["min"], s["max"]) >= rad:
        return False
    if any(disc_in_hole(h, x, y, rad) for h in holes):
        return False
    # general case: sample the disc
    n_r = max(2, int(rad / 0.0003))
    for a in range(n_r + 1):
        rr = rad * a / n_r
        n_t = max(1, int(2 * math.pi * rr / 0.0003))
        for b in range(n_t):
            t = 2 * math.pi * b / n_t
            px, py = x + rr * math.cos(t), y + rr * math.sin(t)
            if s["min"][0] <= px <= s["max"][0] and s["min"][1] <= py <= s["max"][1] \
                    and not any(hole_contains(h, px, py) for h in holes):
                return True
    return False


def deck_top_at(L, x, y):
    """Highest deck/floor solid top under (x, y) that is not holed there, or None."""
    best = None
    for s in L["solids"]:
        if s["kind"] not in ("deck", "floor") or s["max"][2] <= L["floor_z"] + EPS:
            continue
        if not (s["min"][0] <= x <= s["max"][0] and s["min"][1] <= y <= s["max"][1]):
            continue
        if any(hole_contains(h, x, y) for h in L["holes"] if h["solid"] == s["id"]):
            continue
        if best is None or s["max"][2] > best["max"][2]:
            best = s
    return best


def lift_arc(L, x0, y0, x1, y1, z_to):
    """Ballistic flight from the ball resting on the floor at (x0,y0) to resting on z_to at
    (x1,y1), as core/ launches it (docs/core.md, Lift pads): the ball's CENTRE peaks at
    lid_z - 2r - lift_lid_margin. Works on the contact point (centre - r) internally.
    Returns (T, vz, samples[(t, x, y, z_centre)]) or None when there is no headroom."""
    r = L["ball"]["radius"]
    z0 = L["floor_z"]
    zp = L["lid_z"] - 2 * r - LIFT_LID_MARGIN - r
    if zp <= z_to + 1e-5:
        return None
    vz = math.sqrt(2 * G_NOM * (zp - z0))
    T = vz / G_NOM + math.sqrt(2 * (zp - z_to) / G_NOM)
    out = []
    n = 400
    for i in range(n + 1):
        t = T * i / n
        f = t / T
        out.append((t, x0 + (x1 - x0) * f, y0 + (y1 - y0) * f, z0 + vz * t - 0.5 * G_NOM * t * t + r))
    return T, vz, out


def arc_collision(L, samples, margin, landing=None):
    """First (t, what) where the ball's sphere (+margin) meets a solid, the frame or the lid.
    As in core/, the final descent onto the top face of the landing deck is exempt."""
    r = L["ball"]["radius"]
    W, H = L["interior"]["width"], L["interior"]["height"]
    holes_of = {}
    for h in L["holes"]:
        holes_of.setdefault(h["solid"], []).append(h)
    tol = 2e-5
    t_apex = max(samples, key=lambda q: q[3])[0]
    for t, x, y, zc in samples:
        if abs(x) > W / 2 - r + tol or abs(y) > H / 2 - r + tol:
            return t, "the frame"
        if zc + r > L["lid_z"] + tol:
            return t, "the lid"
        for s in L["solids"]:
            zlo, zhi = s["min"][2], s["max"][2]
            if s is landing and t > t_apex and zc - r >= zhi - tol:
                continue
            if zc - r >= zhi - tol - margin or zc + r <= zlo + tol - margin:
                continue
            # clearance = distance from the sphere surface; grow the sphere by `margin`
            rm = r + margin
            if zlo <= zc <= zhi:
                re = rm
            else:
                dz = (zc - zhi) if zc > zhi else (zlo - zc)
                re = math.sqrt(max(rm * rm - dz * dz, 0.0))
            if disc_hits_footprint(s, holes_of.get(s["id"], []), x, y, re - tol):
                return t, s["id"]
    return None


def check_lifts(L, R):
    """Contract checks for every lift pad. Returns the list of valid lifts."""
    ok = []
    if not L.get("lifts"):
        return ok
    r = L["ball"]["radius"]
    W, H = L["interior"]["width"], L["interior"]["height"]
    fz = L["floor_z"]
    holes_of = {}
    for h in L["holes"]:
        holes_of.setdefault(h["solid"], []).append(h)
    for lf in L["lifts"]:
        tag = "lift %s" % lf["id"]
        px, py = lf["pos"]
        pr = lf["radius"]
        tx, ty = lf["to"]
        errs = len(R.errors)
        # 1. on the floor, inside the interior, clear of walls (any ball centre on the pad)
        if abs(px) > W / 2 - r - pr + EPS or abs(py) > H / 2 - r - pr + EPS:
            R.err("%s: pad (radius %.1f mm) is closer than a ball radius to the frame" % (tag, pr * 1000))
        for s in L["solids"]:
            if s["min"][2] < fz + 2 * r - EPS and s["max"][2] > fz + EPS:
                if rect_dist(px, py, s["min"], s["max"]) < r + pr - EPS:
                    R.err("%s: pad is not clear of %s (a ball on the pad would intersect it)" % (tag, s["id"]))
        # 2. a hole above with r + 1 mm clearance around the vertical path
        above = [s for s in L["solids"] if s["min"][2] > fz + 2 * r - EPS
                 and s["min"][0] <= px <= s["max"][0] and s["min"][1] <= py <= s["max"][1]]
        if not above:
            R.err("%s: nothing above the pad (a lift needs a deck with a hole over it)" % tag)
        for s in above:
            if not any(disc_in_hole(h, px, py, r + LIFT_HOLE_CLEAR) for h in holes_of.get(s["id"], [])):
                R.err("%s: no hole in %s clears the vertical path by ball radius + 1 mm" % (tag, s["id"]))
        # 3. `to` on a deck top, r + 2 mm from any hole or deck edge; a ball at `to` overlaps no wall
        deck = deck_top_at(L, tx, ty)
        if deck is None:
            R.err("%s: `to` (%.4f, %.4f) is not on a deck top" % (tag, tx, ty))
            continue
        zt = deck["max"][2]
        need = r + LIFT_TO_CLEAR
        if (tx - need < deck["min"][0] - EPS or tx + need > deck["max"][0] + EPS
                or ty - need < deck["min"][1] - EPS or ty + need > deck["max"][1] + EPS):
            R.err("%s: `to` is closer than r + 2 mm to the edge of %s" % (tag, deck["id"]))
        for h in holes_of.get(deck["id"], []):
            if disc_hits_hole(h, tx, ty, need):
                R.err("%s: `to` is closer than r + 2 mm to a hole in %s" % (tag, deck["id"]))
        for w in L["solids"]:
            if w is deck or w["min"][2] > zt + 2 * r or w["max"][2] <= zt + EPS:
                continue
            if rect_dist(tx, ty, w["min"], w["max"]) < r - EPS:
                R.err("%s: a ball at `to` would intersect %s" % (tag, w["id"]))
        # 4. the arc, from the pad centre and from 8 points on the pad rim
        starts = [(px, py)] + [(px + pr * math.cos(k * math.pi / 4), py + pr * math.sin(k * math.pi / 4))
                               for k in range(8)]
        worst = None
        for i, (sx, sy) in enumerate(starts):
            arc = lift_arc(L, sx, sy, tx, ty, zt)
            if arc is None:
                R.err("%s: no headroom: the peak allowed under the lid is below the landing deck" % tag)
                break
            T, vz, samples = arc
            hit = arc_collision(L, samples, LIFT_ARC_MARGIN, landing=deck)
            if hit:
                where = "centre" if i == 0 else "rim point %d" % i
                worst = worst or (where, hit)
        if worst:
            R.err("%s: arc from the pad %s meets %s at t = %.0f ms (margin %.1f mm)" % (
                tag, worst[0], worst[1][1], worst[1][0] * 1000, LIFT_ARC_MARGIN * 1000))
        if len(R.errors) > errs:
            continue
        # info: flight and run-out ahead of the landing point
        T, vz, samples = lift_arc(L, px, py, tx, ty, zt)
        d = math.hypot(tx - px, ty - py)
        vh = d / T
        ux, uy = (tx - px) / max(d, 1e-9), (ty - py) / max(d, 1e-9)
        run = 0.0
        while run < 0.05:
            qx, qy = tx + ux * (run + 0.0005), ty + uy * (run + 0.0005)
            blocked = (abs(qx) > W / 2 - r or abs(qy) > H / 2 - r
                       or deck_top_at(L, qx, qy) is not deck
                       or any(rect_dist(qx, qy, w["min"], w["max"]) < r for w in L["solids"]
                              if w is not deck and w["min"][2] <= zt + 2 * r and w["max"][2] > zt + EPS))
            if blocked:
                break
            run += 0.0005
        R.note("%s: pad (%.1f, %.1f) r %.1f mm -> deck %s at (%.1f, %.1f); hop %.1f mm, launch %.2f m/s up "
               "+ %.2f m/s across, %.0f ms; clear run-out ahead %s" % (
                   lf["id"], px * 1000, py * 1000, pr * 1000, deck["id"], tx * 1000, ty * 1000, d * 1000,
                   vz, vh, T * 1000, ">= 50 mm" if run >= 0.05 else "%.0f mm" % (run * 1000)))
        if run < LIFT_RUNOUT_WARN:
            R.warn("%s lands only %.0f mm before an edge, hole or wall in its direction of travel" % (
                lf["id"], run * 1000))
        ok.append(lf)
    return ok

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


def analyse(L, rc, want_maps=False, lifts=None):
    """Returns dict with solvable flag, components, gem/exit reach and maps.
    With `lifts`, pads add edges floor -> deck (the graph may then have cycles, so the
    gem route search is skipped; use it for the recovery report only)."""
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
        for lf in (lifts or []):
            pi, pj = G.ij(*lf["pos"])
            if comp_of.get((h, pj * nx + pi)) != cid:
                continue
            deck = deck_top_at(L, *lf["to"])
            ht = round(deck["max"][2], 7)
            if ht not in levels:
                continue
            ti, tj = G.ij(*lf["to"])
            kt = tj * nx + ti
            if not (levels[ht][0][kt] and levels[ht][1][kt]):
                continue
            if (ht, kt) not in comp_of:
                work.append(flood(ht, kt))
            comps[cid]["edges"].add(comp_of[(ht, kt)])
            comps[cid].setdefault("lift_edges", set()).add(comp_of[(ht, kt)])
    res["comps"] = comps
    res["root"] = root
    if lifts is not None:
        return res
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

    good_lifts = check_lifts(L, R)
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
    if res.get("comps"):
        recovery_report(L, R, res, good_lifts)
    m = ascii_maps(L, res) if show_map else None
    return R, m


def back_to_start(res):
    """Region ids (reachable from the start) that can get back to the start region."""
    comps, root = res["comps"], res["root"]
    rev = {}
    for cid, c in enumerate(comps):
        for n in c["edges"]:
            rev.setdefault(n, set()).add(cid)
    seen, q = {root}, deque([root])
    while q:
        c = q.popleft()
        for p in rev.get(c, ()):
            if p not in seen:
                seen.add(p)
                q.append(p)
    return seen


def recovery_report(L, R, res, lifts):
    """How many reachable regions can return to the start region, without and with lifts."""
    r = L["ball"]["radius"]
    n0 = len(res["comps"])
    b0 = len(back_to_start(res))
    if not lifts:
        R.note("recovery: %d of %d reachable region(s) can get back to the start region (no lifts)" % (b0, n0))
        return
    rl = analyse(L, r, lifts=lifts)
    back = back_to_start(rl)
    used = sum(1 for c in rl["comps"] if c.get("lift_edges"))
    R.note("recovery: %d of %d reachable region(s) can get back to the start region with lifts "
           "(%d of %d without); %d region(s) hold a pad" % (len(back), len(rl["comps"]), b0, n0, used))
    stuck = [c for i, c in enumerate(rl["comps"]) if i not in back]
    for c in stuck:
        xs = [res["grid"].xy(*reversed(divmod(k, res["grid"].nx)))[0] for k in c["cells"]]
        ys = [res["grid"].xy(*reversed(divmod(k, res["grid"].nx)))[1] for k in c["cells"]]
        if c["cells"]:
            R.note("  no way back from the region at z=%.4f spanning x %.0f..%.0f mm, y %.0f..%.0f mm" % (
                c["h"], min(xs) * 1000, max(xs) * 1000, min(ys) * 1000, max(ys) * 1000))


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
