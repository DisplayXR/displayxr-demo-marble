"""Concept stills of a level: hero (three-quarter), player (straight on, 35 cm), peek.

Needs the scene saved by build_level.py. Run in a background Blender:

  /Applications/Blender.app/Contents/MacOS/Blender -b --python tools/render_concept.py -- \
      first_drop [--views hero,player,peek] [--samples 256] [--res 1600x900]

Writes assets/concept/<level>_<view>.png.

The player and peek cameras are off-axis (Kooima) cameras, as the display renders them:
the eye is at the head position, the image plane is the physical screen (z = 0), so the
screen rectangle stays fixed in the frame while the head moves. The ball, gems, exit marker
and the walnut outer case are added here for the stills only; they are not in the GLB.
"""
import json
import math
import os
import sys

import bpy
from mathutils import Vector

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TEX = os.path.join(ROOT, "assets", "textures")
FRAME_W = 0.006


def args():
    a = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
    o = {"level": "first_drop", "views": ["hero", "player", "peek"], "samples": 256, "res": (1600, 900)}
    i = 0
    while i < len(a):
        if a[i] == "--views":
            o["views"] = a[i + 1].split(","); i += 1
        elif a[i] == "--dicing":
            o["dicing"] = float(a[i + 1])
            i += 1
        elif a[i] == "--disp-case":
            o["disp_case"] = True
        elif a[i] == "--no-rake":
            o["no_rake"] = True
        elif a[i] == "--no-disp":
            o["no_disp"] = True
        elif a[i] == "--samples":
            o["samples"] = int(a[i + 1]); i += 1
        elif a[i] == "--res":
            w, h = a[i + 1].split("x"); o["res"] = (int(w), int(h)); i += 1
        else:
            o["level"] = a[i]
        i += 1
    return o


def principled(name):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    return m, next(n for n in m.node_tree.nodes if n.type == "BSDF_PRINCIPLED")


def chrome_material():
    m, b = principled("chrome")
    nt = m.node_tree
    b.inputs["Base Color"].default_value = (0.92, 0.91, 0.89, 1)
    b.inputs["Metallic"].default_value = 1.0
    p = os.path.join(TEX, "ball_scuff.png")
    if os.path.exists(p):
        t = nt.nodes.new("ShaderNodeTexImage")
        t.image = bpy.data.images.load(p, check_existing=True)
        t.image.colorspace_settings.name = "Non-Color"
        uv = nt.nodes.new("ShaderNodeTexCoord")
        nt.links.new(uv.outputs["UV"], t.inputs["Vector"])
        mr = nt.nodes.new("ShaderNodeMapRange")
        mr.inputs["To Min"].default_value = 0.03
        mr.inputs["To Max"].default_value = 0.6
        nt.links.new(t.outputs["Color"], mr.inputs["Value"])
        nt.links.new(mr.outputs["Result"], b.inputs["Roughness"])
    else:
        b.inputs["Roughness"].default_value = 0.06
    return m


def gem_material():
    m, b = principled("gem")
    b.inputs["Base Color"].default_value = (0.85, 0.12, 0.10, 1)
    b.inputs["Transmission Weight"].default_value = 0.85
    b.inputs["IOR"].default_value = 1.76
    b.inputs["Roughness"].default_value = 0.02
    b.inputs["Emission Color"].default_value = (1.0, 0.25, 0.15, 1)
    b.inputs["Emission Strength"].default_value = 0.6
    return m


def add_ball(L, mat):
    r = L["ball"]["radius"]
    x, y = -0.0625, 0.0110
    deck_top = L["ball"]["start"][2]
    bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=r, location=(x, y, deck_top + r))
    b = bpy.context.active_object
    b.name = "ball"
    bpy.ops.object.shade_smooth()
    b.rotation_euler = (0.4, 0.9, 0.2)
    b.data.materials.append(mat)


def add_gems(L, mat):
    for g in L["gems"]:
        bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=1, radius=g["radius"], location=g["pos"])
        o = bpy.context.active_object
        o.name = "gem_" + g["id"]
        o.scale = (1.0, 1.0, 1.25)
        o.rotation_euler = (0.3, 0.2, 0.5)
        o.data.materials.append(mat)


def add_exit(L, brass):
    e = L["exit"]
    x, y, z = e["pos"]
    bpy.ops.mesh.primitive_torus_add(major_radius=e["radius"], minor_radius=0.0008, location=(x, y, z + 0.0004))
    t = bpy.context.active_object
    t.name = "exit_ring"
    bpy.ops.object.shade_smooth()
    t.data.materials.append(brass)
    m, b = principled("exit_glow")
    b.inputs["Base Color"].default_value = (0.55, 0.36, 0.18, 1)
    b.inputs["Roughness"].default_value = 0.45
    b.inputs["Emission Color"].default_value = (1.0, 0.55, 0.25, 1)
    b.inputs["Emission Strength"].default_value = 0.06
    bpy.ops.mesh.primitive_circle_add(vertices=48, radius=e["radius"] - 0.0006, fill_type="NGON", location=(x, y, z + 0.00015))
    d = bpy.context.active_object
    d.name = "exit_disc"
    d.data.materials.append(m)


def add_case(L, walnut):
    """Walnut outer case around the brass frame, plus a tabletop (stills only)."""
    W, H = L["interior"]["width"], L["interior"]["height"]
    fz = L["floor_z"]
    t = 0.009
    x0, x1 = -W / 2 - FRAME_W, W / 2 + FRAME_W
    y0, y1 = -H / 2 - FRAME_W, H / 2 + FRAME_W
    zb, zt = fz - 0.010, -0.0003
    parts = [((x0 - t, y0 - t, zb), (x1 + t, y0, zt)), ((x0 - t, y1, zb), (x1 + t, y1 + t, zt)),
             ((x0 - t, y0, zb), (x0, y1, zt)), ((x1, y0, zb), (x1 + t, y1, zt)),
             ((x0, y0, zb), (x1, y1, fz - 0.003))]
    for i, (mn, mx) in enumerate(parts):
        bpy.ops.mesh.primitive_cube_add(size=1, location=[(mn[k] + mx[k]) / 2 for k in range(3)])
        c = bpy.context.active_object
        c.name = "case%d" % i
        c.scale = [mx[k] - mn[k] for k in range(3)]
        bpy.ops.object.transform_apply(scale=True)
        bv = c.modifiers.new("b", "BEVEL")
        bv.width = 0.0015
        bv.segments = 4
        bpy.ops.object.shade_smooth()
        # box-projected UVs, grain along the long axis
        me = c.data
        uvl = me.uv_layers.new(name="UVMap")
        la = 0 if (mx[0] - mn[0]) >= (mx[1] - mn[1]) else 1
        for p in me.polygons:
            n = p.normal
            ax = max(range(3), key=lambda k: abs(n[k]))
            for li in p.loop_indices:
                v = me.vertices[me.loops[li].vertex_index].co
                if ax == 2:
                    u, w = v[la], v[1 - la]
                elif ax == 1 - la:
                    u, w = v[la], v[2]
                else:
                    u, w = v[1 - la], v[2]
                uvl.data[li].uv = (u / 0.128 + 0.37 * i, w / 0.128 + 0.21 * i)
        c.data.materials.append(walnut)
    # tabletop: warm linen-grey, matte
    bpy.ops.mesh.primitive_plane_add(size=3.0, location=(0, 0, zb))
    tb = bpy.context.active_object
    tb.name = "table"
    m, b = principled("table")
    b.inputs["Base Color"].default_value = (0.36, 0.31, 0.26, 1)
    b.inputs["Roughness"].default_value = 0.8
    tb.data.materials.append(m)


AMP_MM = {"walnut": 0.18, "oak": 0.22, "brass_floor": 0.03}


def enable_displacement(scene, objects, dicing=3.0):
    """True displacement from <material>_height.png (Cycles adaptive subdivision)."""
    for name, amp in AMP_MM.items():
        m = bpy.data.materials.get(name)
        p = os.path.join(TEX, name + "_height.png")
        if not m or not os.path.exists(p):
            continue
        nt = m.node_tree
        out = next(n for n in nt.nodes if n.type == "OUTPUT_MATERIAL")
        uv = next(n for n in nt.nodes if n.type == "UVMAP" and n.uv_map == "UVMap")
        t = nt.nodes.new("ShaderNodeTexImage")
        t.image = bpy.data.images.load(p, check_existing=True)
        t.image.colorspace_settings.name = "Non-Color"
        t.interpolation = "Cubic"
        nt.links.new(uv.outputs["UV"], t.inputs["Vector"])
        d = nt.nodes.new("ShaderNodeDisplacement")
        d.inputs["Midlevel"].default_value = 0.5
        d.inputs["Scale"].default_value = amp / 1000.0       # height 0..1 spans amp mm
        nt.links.new(t.outputs["Color"], d.inputs["Height"])
        # box-projected UVs jump at every edge, so fade the relief out on bevels:
        # mask = (largest |component| of the true normal) ^ 24 -> 1 on flat faces, ~0 on bevels
        geo = nt.nodes.new("ShaderNodeNewGeometry")
        ab = nt.nodes.new("ShaderNodeVectorMath")
        ab.operation = "ABSOLUTE"
        nt.links.new(geo.outputs["True Normal"], ab.inputs[0])
        sx = nt.nodes.new("ShaderNodeSeparateXYZ")
        nt.links.new(ab.outputs[0], sx.inputs[0])
        m1 = nt.nodes.new("ShaderNodeMath"); m1.operation = "MAXIMUM"
        m2 = nt.nodes.new("ShaderNodeMath"); m2.operation = "MAXIMUM"
        nt.links.new(sx.outputs[0], m1.inputs[0]); nt.links.new(sx.outputs[1], m1.inputs[1])
        nt.links.new(m1.outputs[0], m2.inputs[0]); nt.links.new(sx.outputs[2], m2.inputs[1])
        pw = nt.nodes.new("ShaderNodeMath"); pw.operation = "POWER"
        pw.inputs[1].default_value = 24.0
        nt.links.new(m2.outputs[0], pw.inputs[0])
        sc = nt.nodes.new("ShaderNodeMath"); sc.operation = "MULTIPLY"
        sc.inputs[1].default_value = amp / 1000.0
        nt.links.new(pw.outputs[0], sc.inputs[0])
        nt.links.new(sc.outputs[0], d.inputs["Scale"])
        nt.links.new(d.outputs["Displacement"], out.inputs["Displacement"])
        try:
            m.displacement_method = "DISPLACEMENT"
        except AttributeError:
            m.cycles.displacement_method = "DISPLACEMENT"
        # the normal map carries the same relief: halve it so it is not counted twice
        nm = next((n for n in nt.nodes if n.type == "NORMAL_MAP"), None)
        if nm:
            nm.inputs["Strength"].default_value = 0.5
    scene.cycles.feature_set = "EXPERIMENTAL"
    scene.cycles.dicing_rate = dicing
    scene.cycles.offscreen_dicing_scale = 8.0
    scene.cycles.max_subdivisions = 6
    for ob in objects:
        sub = ob.modifiers.new("adaptive", "SUBSURF")
        sub.subdivision_type = "SIMPLE"
        sub.levels = 0
        try:
            ob.cycles.use_adaptive_subdivision = True
        except AttributeError:
            sub.use_adaptive_subdivision = True


def add_rake_light(energy=2.5):
    """Low grazing light across the grain (grain runs along x), stills only, so the
    true-displacement relief reads. ~14 deg elevation from the north-west; its mirror
    image goes out low to the south-east, away from all three cameras."""
    from mathutils import Vector
    d = bpy.data.lights.new("rake", "AREA")
    d.shape = "RECTANGLE"
    d.size, d.size_y = 0.30, 0.04
    d.energy = energy
    d.color = (1.0, 0.92, 0.82)
    ob = bpy.data.objects.new("rake", d)
    bpy.context.scene.collection.objects.link(ob)
    ob.location = (-0.20, 0.38, 0.17)
    tgt = Vector((0.0, 0.0, -0.002))
    ob.rotation_euler = (tgt - ob.location).to_track_quat("-Z", "Y").to_euler()
    ob.visible_camera = False
    ob.visible_glossy = False


def kooima_camera(name, eye, screen_w, res):
    cd = bpy.data.cameras.new(name)
    cam = bpy.data.objects.new(name, cd)
    bpy.context.scene.collection.objects.link(cam)
    cam.location = eye
    cam.rotation_euler = (0, 0, 0)            # looking down -Z, screen-parallel image plane
    cd.sensor_fit = "HORIZONTAL"
    cd.sensor_width = 36.0
    cd.lens = 36.0 * eye[2] / screen_w
    cd.shift_x = -eye[0] / screen_w
    cd.shift_y = -eye[1] / screen_w
    cd.clip_start = 0.005
    cd.clip_end = 5.0
    return cam


def look_camera(name, eye, target, lens, fstop=None, focus=None):
    cd = bpy.data.cameras.new(name)
    cam = bpy.data.objects.new(name, cd)
    bpy.context.scene.collection.objects.link(cam)
    cam.location = eye
    cam.rotation_euler = (Vector(target) - Vector(eye)).to_track_quat("-Z", "Y").to_euler()
    cd.lens = lens
    cd.clip_start = 0.005
    if fstop:
        cd.dof.use_dof = True
        cd.dof.aperture_fstop = fstop
        cd.dof.focus_distance = focus or (Vector(target) - Vector(eye)).length
    return cam


def main():
    o = args()
    lname = o["level"]
    blend = os.path.join(ROOT, "tools", ".blend", lname + ".blend")
    bpy.ops.wm.open_mainfile(filepath=blend)
    L = json.load(open(os.path.join(ROOT, "levels", lname + ".json")))
    scene = bpy.context.scene
    mats = {m.name: m for m in bpy.data.materials}
    add_ball(L, chrome_material())
    add_gems(L, gem_material())
    add_exit(L, mats["brass"])
    add_case(L, mats["walnut"])
    if not o.get("no_rake"):
        add_rake_light()
    if not o.get("no_disp"):
        # true displacement on the board only; the outer case keeps normal/bump shading
        # (displacing the case doubled memory for no visible gain)
        disp_objs = [ob for ob in bpy.data.objects if ob.type == "MESH" and ob.name == "level"]
        if o.get("disp_case"):
            disp_objs += [ob for ob in bpy.data.objects if ob.type == "MESH" and ob.name.startswith("case")]
        enable_displacement(scene, disp_objs, dicing=o.get("dicing", 6.0))
    scene.render.resolution_x, scene.render.resolution_y = o["res"]
    scene.render.resolution_percentage = 100
    scene.cycles.samples = o["samples"]
    scene.cycles.use_denoising = True
    scene.render.use_persistent_data = False
    scene.cycles.max_bounces = 10
    scene.cycles.transmission_bounces = 8
    scene.cycles.glossy_bounces = 6
    scene.view_settings.view_transform = "AgX"
    try:
        scene.view_settings.look = "AgX - Base Contrast"
    except TypeError:
        pass
    scene.render.image_settings.file_format = "PNG"
    scene.render.image_settings.color_mode = "RGB"
    screen_w = 0.172
    cams = {
        "hero": look_camera("cam_hero", (-0.17, -0.25, 0.20), (0.004, 0.0, -0.012), 56, fstop=5.6),
        "player": kooima_camera("cam_player", (0.0, 0.0, 0.35), screen_w, o["res"]),
        "peek": kooima_camera("cam_peek", (0.06, -0.20, 0.27), screen_w, o["res"]),
    }
    outdir = os.path.join(ROOT, "assets", "concept")
    os.makedirs(outdir, exist_ok=True)
    for v in o["views"]:
        scene.camera = cams[v]
        scene.render.filepath = os.path.join(outdir, "%s_%s.png" % (lname, v))
        print("RENDER", v, scene.render.filepath)
        sys.stdout.flush()
        bpy.ops.render.render(write_still=True)
        print("RENDER done", v)
        sys.stdout.flush()


main()
