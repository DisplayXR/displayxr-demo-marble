"""Build the beauty mesh of a DisplayXR Marble level, bake its lightmap, export GLB.

Run in a background Blender (4.5):

  /Applications/Blender.app/Contents/MacOS/Blender -b --python tools/build_level.py -- \
      levels/first_drop.json [--no-bake] [--samples 256] [--lm-size 1024] [--blend out.blend]

Writes
  assets/meshes/<level>.glb       one mesh "level", contract coordinates (metres, +z out of
                                  the screen; exported with export_yup=False, so NO glTF
                                  Y-up rotation), materials walnut / oak / brass / brass_floor,
                                  TEXCOORD_0 = material UVs (8 texels/mm at 1024 px),
                                  TEXCOORD_1 = lightmap UVs, tangents. No images embedded.
  assets/lightmaps/<level>.png    RGBM, linear light: L = RGB * A * 8 (see docs/assets.md)
  tools/.blend/<level>.blend      the scene with full materials + lights (for render_concept.py)

The mesh does not contain the ball, gems, exit marker or the glass lid; the app draws those.
"""
import json
import math
import os
import random
import sys

import bmesh
import bpy
import numpy as np
from mathutils import Vector

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEX = os.path.join(ROOT, "assets", "textures")
ENV = os.path.join(ROOT, "assets", "env", "studio.hdr")
RGBM_RANGE = 8.0
TILE = {"walnut": 0.128, "oak": 0.128, "brass_floor": 0.128, "brass": 0.064}   # metres per UV unit
FRAME_W = 0.006          # brass frame rim width outside the interior
FRAME_TOP = 0.0          # flush with the glass
UNDER = 0.003            # floor slab thickness below floor_z
# Extra under-deck fill per level (bake + stills only, never in the level JSON): parts of the
# lower floor that sit under solid deck, far from any window, read too dark on the display.
# (x0, x1, y0, y1) in metres, energy in W. Keep it modest: the windows must still glow.
UNDER_FILL = {
    # lower right of long_way_down: the right column and the lw_v2-lw_v1 lane (no window above)
    "long_way_down": [((0.022, 0.075, -0.034, 0.013), 0.032)],
}


def args():
    a = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    o = {"level": None, "bake": True, "samples": 256, "lm": 1024, "blend": None}
    i = 0
    while i < len(a):
        if a[i] == "--no-bake":
            o["bake"] = False
        elif a[i] == "--samples":
            o["samples"] = int(a[i + 1]); i += 1
        elif a[i] == "--lm-size":
            o["lm"] = int(a[i + 1]); i += 1
        elif a[i] == "--blend":
            o["blend"] = a[i + 1]; i += 1
        else:
            o["level"] = a[i]
        i += 1
    return o


# ------------------------------------------------------------------ geometry helpers
def box_obj(name, mn, mx):
    me = bpy.data.meshes.new(name)
    bm = bmesh.new()
    bmesh.ops.create_cube(bm, size=1.0)
    for v in bm.verts:
        v.co = Vector([mn[k] + (v.co[k] + 0.5) * (mx[k] - mn[k]) for k in range(3)])
    bm.to_mesh(me)
    bm.free()
    ob = bpy.data.objects.new(name, me)
    bpy.context.scene.collection.objects.link(ob)
    return ob


def cyl_obj(name, x, y, r, z0, z1, seg=32):
    me = bpy.data.meshes.new(name)
    bm = bmesh.new()
    bmesh.ops.create_cone(bm, cap_ends=True, segments=seg, radius1=r, radius2=r, depth=z1 - z0)
    bmesh.ops.translate(bm, verts=bm.verts, vec=Vector((x, y, 0.5 * (z0 + z1))))
    bm.to_mesh(me)
    bm.free()
    ob = bpy.data.objects.new(name, me)
    bpy.context.scene.collection.objects.link(ob)
    return ob


def weighted_normals(ob):
    for p in ob.data.polygons:
        p.use_smooth = True
    t = ob.modifiers.new("tri", "TRIANGULATE")
    t.quad_method = "BEAUTY"
    t.ngon_method = "BEAUTY"
    m = ob.modifiers.new("wn", "WEIGHTED_NORMAL")
    m.mode = "FACE_AREA"
    m.weight = 100
    m.keep_sharp = True
    m.thresh = 0.01


def apply_mods(ob):
    dg = bpy.context.evaluated_depsgraph_get()
    ev = ob.evaluated_get(dg)
    me = bpy.data.meshes.new_from_object(ev)
    ob.modifiers.clear()
    old = ob.data
    ob.data = me
    bpy.data.meshes.remove(old)


def bevel(ob, width, seg, angle=40, miter="MITER_ARC"):
    m = ob.modifiers.new("bevel", "BEVEL")
    m.width = width
    m.segments = seg
    m.limit_method = "ANGLE"
    m.angle_limit = math.radians(angle)
    m.profile = 0.5
    m.harden_normals = False
    m.miter_outer = miter
    return m


def folded_faces(ob, s):
    """Faces lying in a solid's top or bottom plane but facing the wrong way.

    The bevel can fold the top face over itself: at a hole corner with MITER_ARC (first_drop,
    right edge of H1) or where a hole leaves a web thinner than the bevel (long_way_down's
    north hole sits 0.3 mm from the deck edge). The folded sliver faces down, renders as a
    black wedge, and main()'s hidden-face pass then deletes it, leaving a real gap."""
    zt, zb = s["max"][2], s["min"][2]
    return [p.index for p in ob.data.polygons
            if (abs(p.center.z - zt) < 1e-6 and p.normal.z < 0) or (abs(p.center.z - zb) < 1e-6 and p.normal.z > 0)]


def flip_faces(ob, idx):
    bm = bmesh.new()
    bm.from_mesh(ob.data)
    bm.faces.ensure_lookup_table()
    bmesh.ops.reverse_faces(bm, faces=[bm.faces[i] for i in idx])
    bm.to_mesh(ob.data)
    bm.free()
    ob.data.update()


def assign_uv(ob, material, long_axis, rng):
    """Box-project UVs; grain (texture U) runs along the piece's long horizontal axis."""
    tile = TILE[material]
    me = ob.data
    uvl = me.uv_layers.get("UVMap") or me.uv_layers.new(name="UVMap")
    la, sa = long_axis, 1 - long_axis
    ou, ov = rng.random(), rng.random()
    for p in me.polygons:
        n = p.normal
        ax = max(range(3), key=lambda k: abs(n[k]))
        for li in p.loop_indices:
            c = me.vertices[me.loops[li].vertex_index].co
            if ax == 2:
                u, v = c[la], c[sa]
            elif ax == sa:
                u, v = c[la], c[2]
            else:
                u, v = c[sa], c[2]
            uvl.data[li].uv = (u / tile + ou, v / tile + ov)


def tag(ob, material, long_axis):
    ob["mat"] = material
    ob["long_axis"] = long_axis


SEAM_W = 0.00035          # hairline joint between deck boards
SEAM_D = 0.00020
BOARD_W = 0.0227          # deck boards run along x, about 22.7 mm wide (three across 68 mm)
PIN_R = 0.0008            # brass pin heads on the upper walls
PIN_PROUD = 0.00022


def add_board_seams(ob, s):
    """Hairline V-ish grooves where the deck's boards meet (glued-up walnut panel)."""
    y0, y1 = s["min"][1], s["max"][1]
    n_boards = max(1, int(round((y1 - y0) / BOARD_W)))
    cutters = []
    for k in range(1, n_boards):
        y = y0 + (y1 - y0) * k / n_boards
        c = box_obj("seam%d" % k, [s["min"][0] - 0.001, y - SEAM_W / 2, s["max"][2] - SEAM_D],
                    [s["max"][0] + 0.001, y + SEAM_W / 2, s["max"][2] + 0.001])
        m = ob.modifiers.new("seam", "BOOLEAN")
        m.operation = "DIFFERENCE"
        m.solver = "EXACT"
        m.object = c
        cutters.append(c)
    if cutters:
        apply_mods(ob)
        for c in cutters:
            bpy.data.objects.remove(c)


def wall_pins(w, L):
    """Domed brass pin heads along upper walls (walls standing on a deck)."""
    deck_tops = [d["max"][2] for d in L["solids"] if d["kind"] == "deck"]
    if not any(abs(w["min"][2] - z) < 1e-6 for z in deck_tops):
        return []
    la = 0 if (w["max"][0] - w["min"][0]) >= (w["max"][1] - w["min"][1]) else 1
    a0, a1 = w["min"][la] + 0.0035, w["max"][la] - 0.0035
    c_other = 0.5 * (w["min"][1 - la] + w["max"][1 - la])
    count = max(2, int((a1 - a0) / 0.034) + 1)
    top = w["max"][2]
    out = []
    for k in range(count):
        t = a0 + (a1 - a0) * k / (count - 1)
        x, y = (t, c_other) if la == 0 else (c_other, t)
        p = cyl_obj("pin_%s_%d" % (w["id"], k), x, y, PIN_R, top - 0.0006, top + PIN_PROUD, seg=12)
        bv = bevel(p, 0.00025, 2, angle=60)
        weighted_normals(p)
        apply_mods(p)
        tag(p, "brass", 0)
        out.append(p)
    return out


# ------------------------------------------------------------------ level
def solid_obj(s, L, thick, miter):
    """One deck or wall: box, minus its holes, bevelled, seamed (decks), triangulated."""
    mn, mx = s["min"], s["max"]
    ob = box_obj(s["id"], mn, mx)
    holes = [h for h in L["holes"] if h["solid"] == s["id"]]
    if holes:
        cutters = []
        for i, h in enumerate(holes):
            z0, z1 = mn[2] - 0.002, mx[2] + 0.002
            if h["shape"] == "circle":
                c = cyl_obj("cut%d" % i, h["center"][0], h["center"][1], h["radius"], z0, z1, seg=48)
            else:
                c = box_obj("cut%d" % i, [h["min"][0], h["min"][1], z0], [h["max"][0], h["max"][1], z1])
            cutters.append(c)
        for c in cutters:
            m = ob.modifiers.new("hole", "BOOLEAN")
            m.operation = "DIFFERENCE"
            m.solver = "EXACT"
            m.object = c
        apply_mods(ob)
        for c in cutters:
            bpy.data.objects.remove(c)
    if s["kind"] == "wall":
        bevel(ob, min(0.0012, 0.35 * thick), 4, miter=miter)        # rounded top
    else:
        bevel(ob, min(0.0006, 0.2 * thick), 3, miter=miter)
    apply_mods(ob)
    if s["kind"] == "deck":
        add_board_seams(ob, s)
    for p in ob.data.polygons:
        p.use_smooth = True
    weighted_normals(ob)
    apply_mods(ob)
    return ob


def build(L):
    W, H = L["interior"]["width"], L["interior"]["height"]
    fz = L["floor_z"]
    pieces = []
    solids = {s["id"]: s for s in L["solids"]}
    for s in L["solids"]:
        mn, mx = s["min"], s["max"]
        long_axis = 0 if (mx[0] - mn[0]) >= (mx[1] - mn[1]) else 1
        thick = min(mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2])
        # MITER_ARC first (the look the levels were tuned with); if the bevel folds the top
        # face, retry with MITER_SHARP; if that folds too, keep ARC and flip the folded slivers.
        attempts = []
        for miter in ("MITER_ARC", "MITER_SHARP"):
            ob = solid_obj(s, L, thick, miter)
            bad = folded_faces(ob, s)
            attempts.append((ob, bad, miter))
            if not bad:
                break
        ob, bad, miter = min(attempts, key=lambda a: (len(a[1]) > 0, a[2] != "MITER_ARC"))
        for o2, _, _ in attempts:
            if o2 is not ob:
                bpy.data.objects.remove(o2)
        ob.name = s["id"]
        if bad:
            flip_faces(ob, bad)
            print("BUILD %s: bevel folded %d faces with every miter; flipped them" % (s["id"], len(bad)))
        elif miter != "MITER_ARC":
            print("BUILD %s: bevel folded with MITER_ARC; used %s" % (s["id"], miter))
        tag(ob, s["material"], long_axis)
        pieces.append(ob)
        if s["kind"] == "wall":
            pieces += wall_pins(s, L)

    # implied floor and frame
    fl = box_obj("floor", [-W / 2 - FRAME_W / 2, -H / 2 - FRAME_W / 2, fz - UNDER], [W / 2 + FRAME_W / 2, H / 2 + FRAME_W / 2, fz])
    weighted_normals(fl)
    apply_mods(fl)
    tag(fl, "brass_floor", 0)
    pieces.append(fl)
    zb = fz - UNDER
    bars = [
        ("frame_s", [-W / 2 - FRAME_W, -H / 2 - FRAME_W, zb], [W / 2 + FRAME_W, -H / 2, FRAME_TOP], 0),
        ("frame_n", [-W / 2 - FRAME_W, H / 2, zb], [W / 2 + FRAME_W, H / 2 + FRAME_W, FRAME_TOP], 0),
        ("frame_w", [-W / 2 - FRAME_W, -H / 2, zb], [-W / 2, H / 2, FRAME_TOP], 1),
        ("frame_e", [W / 2, -H / 2, zb], [W / 2 + FRAME_W, H / 2, FRAME_TOP], 1),
    ]
    for name, mn, mx, la in bars:
        ob = box_obj(name, mn, mx)
        bevel(ob, 0.0008, 3)
        for p in ob.data.polygons:
            p.use_smooth = True
        weighted_normals(ob)
        apply_mods(ob)
        tag(ob, "brass", la)
        pieces.append(ob)

    # brass pillars: on top of lower walls, under deck material (not under holes)
    decks = [s for s in L["solids"] if s["kind"] == "deck"]
    r_p = 0.0014
    n_pill = 0
    for w in L["solids"]:
        if w["kind"] != "wall":
            continue
        for d in decks:
            if w["max"][2] >= d["min"][2] - 0.001:
                continue
            la = 0 if (w["max"][0] - w["min"][0]) >= (w["max"][1] - w["min"][1]) else 1
            a0, a1 = w["min"][la] + 0.004, w["max"][la] - 0.004
            c_other = 0.5 * (w["min"][1 - la] + w["max"][1 - la])
            length = a1 - a0
            if length <= 0:
                continue
            count = max(2, int(length / 0.032) + 1)
            for k in range(count):
                t = a0 + length * k / (count - 1)
                x, y = (t, c_other) if la == 0 else (c_other, t)
                if not (d["min"][0] + 0.003 < x < d["max"][0] - 0.003 and d["min"][1] + 0.003 < y < d["max"][1] - 0.003):
                    continue
                blocked = False
                for h in L["holes"]:
                    if h["solid"] != d["id"]:
                        continue
                    m = r_p + 0.0015
                    if h["shape"] == "circle":
                        if math.hypot(x - h["center"][0], y - h["center"][1]) < h["radius"] + m:
                            blocked = True
                    elif h["min"][0] - m < x < h["max"][0] + m and h["min"][1] - m < y < h["max"][1] + m:
                        blocked = True
                if blocked:
                    continue
                p = cyl_obj("pillar%d" % n_pill, x, y, r_p, w["max"][2] - 0.0005, d["min"][2] + 0.0003, seg=16)
                bevel(p, 0.0003, 1, angle=60)
                weighted_normals(p)
                apply_mods(p)
                tag(p, "brass", 0)
                pieces.append(p)
                n_pill += 1
    print("BUILD pillars", n_pill)
    return pieces


# ------------------------------------------------------------------ materials
def load_img(name, colorspace):
    path = os.path.join(TEX, name)
    img = bpy.data.images.load(path, check_existing=True)
    img.colorspace_settings.name = colorspace
    return img


def make_material(name):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt = m.node_tree
    for n in list(nt.nodes):
        nt.nodes.remove(n)
    out = nt.nodes.new("ShaderNodeOutputMaterial")
    bsdf = nt.nodes.new("ShaderNodeBsdfPrincipled")
    nt.links.new(bsdf.outputs["BSDF"], out.inputs["Surface"])
    uv = nt.nodes.new("ShaderNodeUVMap")
    uv.uv_map = "UVMap"
    alb = nt.nodes.new("ShaderNodeTexImage")
    alb.image = load_img(name + "_albedo.png", "sRGB")
    orm = nt.nodes.new("ShaderNodeTexImage")
    orm.image = load_img(name + "_orm.png", "Non-Color")
    nrm = nt.nodes.new("ShaderNodeTexImage")
    nrm.image = load_img(name + "_normal.png", "Non-Color")
    for t in (alb, orm, nrm):
        nt.links.new(uv.outputs["UV"], t.inputs["Vector"])
    sep = nt.nodes.new("ShaderNodeSeparateColor")
    nt.links.new(orm.outputs["Color"], sep.inputs["Color"])
    nt.links.new(alb.outputs["Color"], bsdf.inputs["Base Color"])
    nt.links.new(sep.outputs["Green"], bsdf.inputs["Roughness"])
    nt.links.new(sep.outputs["Blue"], bsdf.inputs["Metallic"])
    nm = nt.nodes.new("ShaderNodeNormalMap")
    nm.uv_map = "UVMap"
    nt.links.new(nrm.outputs["Color"], nm.inputs["Color"])
    nt.links.new(nm.outputs["Normal"], bsdf.inputs["Normal"])
    if name in ("walnut", "oak"):
        # satin lacquer: thin clear coat over the wood
        bsdf.inputs["Coat Weight"].default_value = 0.12
        bsdf.inputs["Coat Roughness"].default_value = 0.3
        bsdf.inputs["Specular IOR Level"].default_value = 0.4
    return m


def make_bake_material(name):
    """Diffuse proxy with the same albedo; metals baked as diffuse so the lightmap has irradiance."""
    m = bpy.data.materials.new("bake_" + name)
    m.use_nodes = True
    nt = m.node_tree
    bsdf = next(n for n in nt.nodes if n.type == "BSDF_PRINCIPLED")
    uv = nt.nodes.new("ShaderNodeUVMap")
    uv.uv_map = "UVMap"
    alb = nt.nodes.new("ShaderNodeTexImage")
    alb.image = load_img(name + "_albedo.png", "sRGB")
    nt.links.new(uv.outputs["UV"], alb.inputs["Vector"])
    nt.links.new(alb.outputs["Color"], bsdf.inputs["Base Color"])
    bsdf.inputs["Metallic"].default_value = 0.0
    bsdf.inputs["Roughness"].default_value = 1.0
    return m


# ------------------------------------------------------------------ lights
def setup_lighting(scene, L):
    world = bpy.data.worlds.new("studio")
    scene.world = world
    world.use_nodes = True
    nt = world.node_tree
    bg = next(n for n in nt.nodes if n.type == "BACKGROUND")
    env = nt.nodes.new("ShaderNodeTexEnvironment")
    if os.path.exists(ENV):
        env.image = bpy.data.images.load(ENV, check_existing=True)
        nt.links.new(env.outputs["Color"], bg.inputs["Color"])
    mp = nt.nodes.new("ShaderNodeMapping")
    tc = nt.nodes.new("ShaderNodeTexCoord")
    nt.links.new(tc.outputs["Generated"], mp.inputs["Vector"])
    nt.links.new(mp.outputs["Vector"], env.inputs["Vector"])
    mp.inputs["Rotation"].default_value[2] = math.radians(200)
    bg.inputs["Strength"].default_value = 0.32
    # warm, broad key from upper left, in front of the screen
    kd = bpy.data.lights.new("key", "AREA")
    kd.shape = "RECTANGLE"
    kd.size, kd.size_y = 0.35, 0.25
    kd.energy = 22.0
    kd.color = (1.0, 0.87, 0.70)
    key = bpy.data.objects.new("key", kd)
    key.location = (-0.45, 0.30, 0.35)
    scene.collection.objects.link(key)
    tgt = Vector((0.0, 0.0, -0.01))
    key.rotation_euler = (tgt - key.location).to_track_quat("-Z", "Y").to_euler()
    # soft warm fill from lower right so the lower deck never goes dark
    fd = bpy.data.lights.new("fill", "AREA")
    fd.shape = "DISK"
    fd.size = 0.40
    fd.energy = 9.0
    fd.color = (1.0, 0.93, 0.84)
    fill = bpy.data.objects.new("fill", fd)
    fill.location = (0.30, -0.25, 0.45)
    scene.collection.objects.link(fill)
    fill.rotation_euler = (tgt - fill.location).to_track_quat("-Z", "Y").to_euler()
    # art-directed lift for the lower deck: a broad, dim, warm panel just under the deck,
    # facing the floor, invisible to camera and reflections. The real box would be darker;
    # the display needs the lower deck readable (no black voids).
    deck_bottom = min([s["min"][2] for s in L["solids"] if s["kind"] == "deck"] or [L["floor_z"] + 0.012])
    gd = bpy.data.lights.new("under_glow", "AREA")
    gd.shape = "RECTANGLE"
    gd.size, gd.size_y = L["interior"]["width"] * 0.9, L["interior"]["height"] * 0.85
    gd.energy = 0.05
    gd.color = (1.0, 0.86, 0.66)
    glow = bpy.data.objects.new("under_glow", gd)
    glow.location = (0.0, 0.0, deck_bottom - 0.001)
    glow.visible_camera = False
    glow.visible_glossy = False
    glow.visible_transmission = False
    scene.collection.objects.link(glow)
    for k, ((x0, x1, y0, y1), watts) in enumerate(UNDER_FILL.get(L.get("_file", ""), [])):
        fd = bpy.data.lights.new("under_fill%d" % k, "AREA")
        fd.shape = "RECTANGLE"
        fd.size, fd.size_y = x1 - x0, y1 - y0
        fd.energy = watts
        fd.color = (1.0, 0.86, 0.66)
        fo = bpy.data.objects.new("under_fill%d" % k, fd)
        fo.location = ((x0 + x1) / 2, (y0 + y1) / 2, deck_bottom - 0.001)
        fo.visible_camera = False
        fo.visible_glossy = False
        fo.visible_transmission = False
        scene.collection.objects.link(fo)
        print("BUILD under-deck fill", k, (x0, x1, y0, y1), watts, "W")


def setup_cycles(scene, samples):
    scene.render.engine = "CYCLES"
    try:
        prefs = bpy.context.preferences.addons["cycles"].preferences
        prefs.compute_device_type = "METAL"
        prefs.get_devices()
        for d in prefs.devices:
            d.use = True
        scene.cycles.device = "GPU"
    except Exception as e:  # noqa
        print("GPU setup failed, CPU:", e)
    scene.cycles.samples = samples
    scene.cycles.use_denoising = True


# ------------------------------------------------------------------ main
def main():
    o = args()
    if not o["level"]:
        print("usage: ... -- levels/<name>.json")
        sys.exit(2)
    lp = o["level"] if os.path.isabs(o["level"]) else os.path.join(ROOT, o["level"])
    L = json.load(open(lp))
    lname = os.path.splitext(os.path.basename(lp))[0]
    L["_file"] = lname          # keys UNDER_FILL; not part of the level format
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    scene.unit_settings.system = "METRIC"
    rng = random.Random(lname)
    pieces = build(L)
    for ob in pieces:
        assign_uv(ob, ob["mat"], ob["long_axis"], rng)
    mats = {n: make_material(n) for n in ("walnut", "oak", "brass", "brass_floor")}
    for ob in pieces:
        ob.data.materials.clear()
        ob.data.materials.append(mats[ob["mat"]])
    # join into one mesh
    bpy.ops.object.select_all(action="DESELECT")
    for ob in pieces:
        ob.select_set(True)
    bpy.context.view_layer.objects.active = pieces[0]
    bpy.ops.object.join()
    lvl = bpy.context.view_layer.objects.active
    lvl.name = "level"
    lvl.data.name = "level"
    me = lvl.data
    # drop faces nobody can see: downward faces resting on a deck / the floor (wall bottoms)
    # and the underside of the floor slab and frame
    rest = [L["floor_z"] - UNDER, L["floor_z"]] + [s["max"][2] for s in L["solids"] if s["kind"] in ("deck", "floor")]
    hidden = [p.index for p in me.polygons
              if p.normal.z < -0.99 and any(abs(p.center.z - z) < 1e-4 for z in rest)]
    bm = bmesh.new()
    bm.from_mesh(me)
    bm.faces.ensure_lookup_table()
    bmesh.ops.delete(bm, geom=[bm.faces[i] for i in hidden], context="FACES")
    bm.to_mesh(me)
    bm.free()
    print("BUILD removed hidden faces", len(hidden))
    # lightmap UVs
    lm = me.uv_layers.new(name="lightmap")
    me.uv_layers.active = lm
    bpy.ops.object.mode_set(mode="EDIT")
    bpy.ops.mesh.select_all(action="SELECT")
    bpy.ops.uv.smart_project(angle_limit=math.radians(60), island_margin=0.003, area_weight=0.0,
                             correct_aspect=True, scale_to_bounds=False)
    bpy.ops.uv.pack_islands(rotate=True, margin=0.004)
    bpy.ops.object.mode_set(mode="OBJECT")
    me.uv_layers["UVMap"].active_render = True
    me.uv_layers.active = me.uv_layers["UVMap"]
    tris = sum(len(p.vertices) - 2 for p in me.polygons)
    print("BUILD triangles", tris, "verts", len(me.vertices))

    setup_lighting(scene, L)
    setup_cycles(scene, o["samples"])

    os.makedirs(os.path.join(ROOT, "assets", "meshes"), exist_ok=True)
    glb = os.path.join(ROOT, "assets", "meshes", lname + ".glb")
    bpy.ops.object.select_all(action="DESELECT")
    lvl.select_set(True)
    bpy.ops.export_scene.gltf(filepath=glb, export_format="GLB", use_selection=True, export_yup=False,
                              export_tangents=True, export_texcoords=True, export_normals=True,
                              export_materials="EXPORT", export_image_format="NONE", export_apply=True,
                              export_lights=False, export_cameras=False)
    print("BUILD wrote", glb, os.path.getsize(glb))
    blend = o["blend"] or os.path.join(ROOT, "tools", ".blend", lname + ".blend")
    os.makedirs(os.path.dirname(blend), exist_ok=True)
    bpy.ops.wm.save_as_mainfile(filepath=blend)
    print("BUILD wrote", blend)

    if not o["bake"]:
        return
    size = o["lm"]
    img = bpy.data.images.new("lightmap_bake", size, size, float_buffer=True, alpha=False)
    img.colorspace_settings.name = "Non-Color"
    final = [s.material for s in lvl.material_slots]
    for i, s in enumerate(lvl.material_slots):
        bm = make_bake_material(final[i].name)
        nt = bm.node_tree
        uvn = nt.nodes.new("ShaderNodeUVMap")
        uvn.uv_map = "lightmap"
        t = nt.nodes.new("ShaderNodeTexImage")
        t.image = img
        nt.links.new(uvn.outputs["UV"], t.inputs["Vector"])
        nt.nodes.active = t
        s.material = bm
    scene.render.bake.margin = 8
    scene.render.bake.margin_type = "EXTEND"
    scene.render.bake.use_pass_direct = True
    scene.render.bake.use_pass_indirect = True
    scene.render.bake.use_pass_color = False
    bpy.context.view_layer.objects.active = lvl
    lvl.select_set(True)
    me.uv_layers.active = me.uv_layers["lightmap"]      # bake rasterises with the ACTIVE uv map
    print("BAKE start", size, "px", o["samples"], "samples")
    sys.stdout.flush()
    bpy.ops.object.bake(type="DIFFUSE", pass_filter={"DIRECT", "INDIRECT"}, margin=8, use_clear=True,
                        target="IMAGE_TEXTURES")
    px = np.array(img.pixels[:], dtype=np.float32).reshape(size, size, 4)[..., :3].copy()
    # texels that thin triangles read but the bake never wrote (black wedges on bevels)
    me.calc_loop_triangles()
    luv = me.uv_layers["lightmap"].data
    tri_uv = np.array([[luv[li].uv[:] for li in t.loops] for t in me.loop_triangles], dtype=np.float64)
    tri_vid = np.array([t.vertices[:] for t in me.loop_triangles], dtype=np.int64)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from lightmap_fill import fill_unbaked
    nfill = fill_unbaked(px, tri_uv, tri_vid)
    print("BAKE filled %d unbaked texels under thin triangles" % nfill)
    # RGBM, linear: L = rgb * a * RANGE
    m = np.clip(px.max(axis=-1) / RGBM_RANGE, 1e-6, 1.0)
    m = np.ceil(m * 255.0) / 255.0
    rgb = np.clip(px / (m[..., None] * RGBM_RANGE), 0, 1)
    out = np.concatenate([rgb, m[..., None]], axis=-1)
    enc = bpy.data.images.new("lightmap_rgbm", size, size, alpha=True)
    enc.colorspace_settings.name = "Non-Color"
    enc.alpha_mode = "STRAIGHT"
    enc.pixels.foreach_set(out.ravel())
    os.makedirs(os.path.join(ROOT, "assets", "lightmaps"), exist_ok=True)
    lpng = os.path.join(ROOT, "assets", "lightmaps", lname + ".png")
    enc.filepath_raw = lpng
    enc.file_format = "PNG"
    scene.render.image_settings.color_mode = "RGBA"
    enc.save()
    lum = px @ np.array([0.2126, 0.7152, 0.0722])
    used = lum > 1e-5
    print("BAKE wrote %s  lum p1 %.3f p50 %.3f p99 %.3f max %.3f (covered %.0f%%)" % (
        lpng, np.percentile(lum[used], 1), np.percentile(lum[used], 50), np.percentile(lum[used], 99),
        lum.max(), 100.0 * used.mean()))
    for i, s in enumerate(lvl.material_slots):
        s.material = final[i]
    me.uv_layers.active = me.uv_layers["UVMap"]


main()
