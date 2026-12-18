"""Lifestyle mockups: the real case in context (desk with a laptop, flat lay
with a written word backup, close-ups). Device geometry and screens come from
device.py, i.e. the real case STL and the firmware's simulator screenshots.

The laptop shows a generic wallet window (assets/laptop_screen.png), not any
real app's UI. The word card carries the project's demo seed "happy gold fish ... satoshi"
(the seed the device screens show, fingerprint 963ee9d9); the half-written
one has the New seed screenshot's first four words (assets/make_word_card.py).

Run from the repo root:
    blender -b -P marketing/renders/scenes.py
Options (env): SAMPLES=256, PCT=100, ONLY=a,b,c,d,e,f (e: the complete kit, f: the three
part pictures, both for parts/)
"""
import os, sys, math
import bmesh
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from device import *   # noqa: F401,F403
from mathutils import Vector

ASSETS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "assets")
ONLY = os.environ.get("ONLY", "")
# Standard clips the bright room lights where AgX rolled them off: a stop down
scene.view_settings.exposure = float(os.environ.get("EXPOSURE", -1.0))


def want(n):
    return not ONLY or n in ONLY.split(",")


def link(ob, parent=None):
    if ob.name not in bpy.context.collection.objects:
        bpy.context.collection.objects.link(ob)
    ob.parent = parent
    return ob


def node_mat(name):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    return m, m.node_tree, m.node_tree.nodes["Principled BSDF"]


# ---------------------------------------------------------------- surfaces
def wood_mat():
    m, nt, p = node_mat("wood")
    tc = nt.nodes.new("ShaderNodeTexCoord")
    mp = nt.nodes.new("ShaderNodeMapping")
    mp.inputs["Scale"].default_value = (0.35, 0.05, 0.35)   # grain runs along Y
    wave = nt.nodes.new("ShaderNodeTexWave")
    wave.wave_type = 'BANDS'; wave.bands_direction = 'X'
    wave.inputs["Scale"].default_value = 1.6
    wave.inputs["Distortion"].default_value = 3.0
    wave.inputs["Detail"].default_value = 3.0
    noise = nt.nodes.new("ShaderNodeTexNoise")
    noise.inputs["Scale"].default_value = 8.0
    mix = nt.nodes.new("ShaderNodeMix"); mix.data_type = 'FLOAT'
    mix.inputs["Factor"].default_value = 0.25
    ramp = nt.nodes.new("ShaderNodeValToRGB")
    ramp.color_ramp.elements[0].color = (0.28, 0.16, 0.08, 1)
    ramp.color_ramp.elements[1].color = (0.52, 0.34, 0.19, 1)
    nt.links.new(tc.outputs["Object"], mp.inputs["Vector"])
    nt.links.new(mp.outputs["Vector"], wave.inputs["Vector"])
    nt.links.new(mp.outputs["Vector"], noise.inputs["Vector"])
    nt.links.new(wave.outputs["Fac"], mix.inputs["A"])
    nt.links.new(noise.outputs["Fac"], mix.inputs["B"])
    nt.links.new(mix.outputs["Result"], ramp.inputs["Fac"])
    nt.links.new(ramp.outputs["Color"], p.inputs["Base Color"])
    p.inputs["Roughness"].default_value = 0.45
    p.inputs["Coat Weight"].default_value = 0.25
    return m


def linen_mat():
    m, nt, p = node_mat("linen")
    tc = nt.nodes.new("ShaderNodeTexCoord")
    fine = nt.nodes.new("ShaderNodeTexNoise"); fine.inputs["Scale"].default_value = 60.0
    fine.inputs["Detail"].default_value = 8.0
    broad = nt.nodes.new("ShaderNodeTexNoise"); broad.inputs["Scale"].default_value = 0.08
    ramp = nt.nodes.new("ShaderNodeValToRGB")
    ramp.color_ramp.elements[0].color = (0.70, 0.67, 0.62, 1)
    ramp.color_ramp.elements[1].color = (0.80, 0.77, 0.72, 1)
    bump = nt.nodes.new("ShaderNodeBump"); bump.inputs["Strength"].default_value = 0.08
    nt.links.new(tc.outputs["Object"], fine.inputs["Vector"])
    nt.links.new(tc.outputs["Object"], broad.inputs["Vector"])
    nt.links.new(broad.outputs["Fac"], ramp.inputs["Fac"])
    nt.links.new(ramp.outputs["Color"], p.inputs["Base Color"])
    nt.links.new(fine.outputs["Fac"], bump.inputs["Height"])
    nt.links.new(bump.outputs["Normal"], p.inputs["Normal"])
    p.inputs["Roughness"].default_value = 0.9
    return m


def slate_mat():
    m, nt, p = node_mat("slate")
    noise = nt.nodes.new("ShaderNodeTexNoise")
    noise.inputs["Scale"].default_value = 3.0
    noise.inputs["Detail"].default_value = 12.0
    ramp = nt.nodes.new("ShaderNodeValToRGB")
    ramp.color_ramp.elements[0].color = (0.045, 0.047, 0.05, 1)
    ramp.color_ramp.elements[1].color = (0.085, 0.088, 0.092, 1)
    bump = nt.nodes.new("ShaderNodeBump"); bump.inputs["Strength"].default_value = 0.15
    nt.links.new(noise.outputs["Fac"], ramp.inputs["Fac"])
    nt.links.new(ramp.outputs["Color"], p.inputs["Base Color"])
    nt.links.new(noise.outputs["Fac"], bump.inputs["Height"])
    nt.links.new(bump.outputs["Normal"], p.inputs["Normal"])
    p.inputs["Roughness"].default_value = 0.85
    return m


def ground(material):
    bpy.ops.mesh.primitive_plane_add(size=300, location=(0, 0, 0))
    g = bpy.context.object
    g.name = "ground"
    g.data.materials.append(material)
    return g


# ---------------------------------------------------------------- props
m_alu = mat("alu", (0.72, 0.72, 0.74, 1), rough=0.32, metal=1.0)
m_keys = mat("keys", (0.03, 0.03, 0.035, 1), rough=0.6)
m_bezel = mat("bezel", (0.01, 0.01, 0.012, 1), rough=0.1, coat=1.0)
m_cable = mat("cable", (0.02, 0.02, 0.02, 1), rough=0.55)
m_plug = mat("plug", (0.025, 0.025, 0.025, 1), rough=0.45)


def emissive_image(name, path, strength=1.4, gloss=1.0):
    m, nt, p = node_mat(name)
    tex = nt.nodes.new("ShaderNodeTexImage")
    tex.image = bpy.data.images.load(path)
    p.inputs["Base Color"].default_value = (0, 0, 0, 1)
    p.inputs["Roughness"].default_value = 0.08 if gloss else 0.6
    p.inputs["Coat Weight"].default_value = gloss
    p.inputs["Specular IOR Level"].default_value = 0.5 if gloss else 0.05
    p.inputs["Emission Strength"].default_value = strength
    nt.links.new(tex.outputs["Color"], p.inputs["Emission Color"])
    return m


def laptop(loc, rz, open_deg=112):
    root = bpy.data.objects.new("laptop", None)
    link(root)
    W, D = 30.4, 21.2
    rounded_box("lt_base", W, D, 1.3, 1.0, 0.25, m_alu, root, (0, 0, 0.65))
    rounded_box("lt_keys", 26.5, 10.5, 0.05, 0.4, 0.0, m_keys, root, (0, 2.2, 1.31))
    rounded_box("lt_pad", 11.5, 7.0, 0.04, 0.4, 0.0, mat("pad", (0.6, 0.6, 0.62, 1), rough=0.25, metal=1.0),
                root, (0, -6.0, 1.31))
    hinge = bpy.data.objects.new("lt_hinge", None)
    link(hinge, root)
    hinge.location = (0, D / 2, 1.3)
    hinge.rotation_euler = (-math.radians(open_deg), 0, 0)
    rounded_box("lt_lid", W, D - 0.4, 0.5, 1.0, 0.2, m_alu, hinge, (0, -(D - 0.4) / 2, 0.25))
    rounded_box("lt_glass", W - 0.6, D - 1.0, 0.04, 0.8, 0.0, mat("lt_bezel", (0.01, 0.01, 0.012, 1), rough=0.5), hinge,
                (0, -(D - 0.4) / 2, -0.03))
    bpy.ops.mesh.primitive_plane_add(size=1)
    scr = bpy.context.object
    scr.scale = (27.6, 17.25, 1)
    scr.location = (0, -(D - 0.4) / 2 - 0.4, -0.055)
    scr.rotation_euler = (math.pi, 0, 0)             # screen faces out of the lid's inner side
    scr.data.materials.append(emissive_image("lt_screen", os.path.join(ASSETS, "laptop_screen.png"), 1.6, gloss=0.0))
    link(scr, hinge)
    root.location = loc
    root.rotation_euler = (0, 0, rz)
    return root


def seed_card(loc, rz, image="word_card.png"):
    """Paper word card, credit-card size, written by hand (assets/word_card*.png)."""
    m, nt, p = node_mat(image)
    tc = nt.nodes.new("ShaderNodeTexCoord")
    tex = nt.nodes.new("ShaderNodeTexImage")
    tex.image = bpy.data.images.load(os.path.join(ASSETS, image))
    tex.extension = 'EXTEND'
    nt.links.new(tc.outputs["UV"], tex.inputs["Vector"])
    nt.links.new(tex.outputs["Color"], p.inputs["Base Color"])
    noise = nt.nodes.new("ShaderNodeTexNoise"); noise.inputs["Scale"].default_value = 300.0
    bump = nt.nodes.new("ShaderNodeBump"); bump.inputs["Strength"].default_value = 0.05
    nt.links.new(noise.outputs["Fac"], bump.inputs["Height"])
    nt.links.new(bump.outputs["Normal"], p.inputs["Normal"])
    p.inputs["Roughness"].default_value = 0.85
    p.inputs["Specular IOR Level"].default_value = 0.2

    bpy.ops.mesh.primitive_plane_add(size=1)
    ob = bpy.context.object
    ob.name = "word_card"
    ob.scale = (8.56, 5.4, 1)
    bpy.ops.object.transform_apply(location=False, rotation=False, scale=True)
    bev = ob.modifiers.new("corners", 'BEVEL')
    bev.affect = 'VERTICES'; bev.width = 0.3; bev.segments = 8
    ob.data.materials.append(m)
    ob.location = (loc[0], loc[1], 0.02)
    ob.rotation_euler = (0, 0, rz)
    return ob


def usb_cable(dev_root, path_world):
    """Plug at the device's USB-C cutout, cable following path_world (XY points on the ground)."""
    # plug overmold sticking out of the bottom wall (device-local coords, cm)
    rounded_box(dev_root.name + "_plug", 1.15, 2.2, 0.62, 0.3, 0.12, m_plug, dev_root, (0, -3.13 - 1.0, -0.88))
    dev_root.matrix_world.translation  # ensure matrices are current
    bpy.context.view_layer.update()
    start = dev_root.matrix_world @ Vector((0, -3.13 - 2.1, -0.88))
    cu = bpy.data.curves.new("cable", 'CURVE')
    cu.dimensions = '3D'
    cu.bevel_depth = 0.17
    cu.bevel_resolution = 6
    sp = cu.splines.new('BEZIER')
    pts = [start] + [Vector((x, y, 0.17)) for x, y in path_world]
    sp.bezier_points.add(len(pts) - 1)
    for bp, co in zip(sp.bezier_points, pts):
        bp.co = co
        bp.handle_left_type = bp.handle_right_type = 'AUTO'
    ob = bpy.data.objects.new("cable", cu)
    link(ob)
    cu.materials.append(m_cable)
    return ob


def area(name, loc, size, power, color=(1, 0.97, 0.92), target=(0, 0, 0)):
    l = bpy.data.lights.new(name, 'AREA'); l.size = size; l.energy = power; l.color = color
    o = bpy.data.objects.new(name, l); link(o)
    o.location = loc
    o.rotation_euler = (Vector(target) - Vector(loc)).to_track_quat('-Z', 'Y').to_euler()
    return o


def clear_scene():
    keep = {"cam"}
    for o in list(bpy.data.objects):
        if o.name in keep or o.hide_render and o.type == 'MESH':
            continue
        bpy.data.objects.remove(o, do_unlink=True)


def world(color, strength):
    w = bpy.data.worlds.new("w"); scene.world = w
    w.use_nodes = True
    bg = w.node_tree.nodes["Background"]
    bg.inputs["Color"].default_value = color
    bg.inputs["Strength"].default_value = strength


def top_down(fname, xy, height, lens=50, rz=0.0):
    cam.location = (xy[0], xy[1], height)
    cam.rotation_euler = (0, 0, rz)
    cam_data.lens = lens
    cam_data.dof.focus_distance = height - 1.7
    cam_data.dof.aperture_fstop = 8.0
    scene.render.filepath = os.path.join(OUT, fname)
    bpy.ops.render.render(write_still=True)
    print("wrote", scene.render.filepath)


# ---------------------------------------------------------------- scenes
if want("a"):   # desk: reviewing a transaction, laptop showing the QR behind
    clear_scene()
    world((0.75, 0.72, 0.68, 1), 0.5)
    ground(linen_mat())
    laptop((1.5, 25, 0), math.radians(-4))
    dev = device("dev_a", SIGNAL, "7_psbt_overview", (0, 0, UP), (0, 0, math.radians(12)))
    usb_cable(dev, [(-4, -9), (-11, -12), (-22, -11)])
    area("window", (-45, -20, 40), 40, 70000, (1.0, 0.96, 0.9))
    area("fill", (40, -35, 25), 25, 9000, (0.9, 0.95, 1.0))
    area("rim", (20, 40, 30), 20, 12000)
    cam_data.dof.aperture_fstop = 2.8
    shoot("10_desk.png", (2.5, -17, 10.5), (0.6, 5, 3.0), (0, 0.2, 1.7), lens=34)

if want("b"):   # flat lay on slate: device, written word backup, cable
    clear_scene()
    world((0.5, 0.5, 0.52, 1), 0.4)
    ground(slate_mat())
    dev = device("dev_b", SIGNAL, "4_seed_menu", (-3.2, 0.4, UP), (0, 0, math.radians(-6)))
    usb_cable(dev, [(-4.5, -9), (-1, -13), (6, -12), (14, -15)])
    seed_card((4.6, 1.6, 0), math.radians(9))
    area("key", (-25, 20, 50), 35, 60000, (1.0, 0.97, 0.92))
    area("fill", (30, -25, 35), 25, 12000, (0.9, 0.95, 1.0))
    top_down("11_flatlay.png", (0.8, -0.6), 30, lens=50)

if want("c"):   # close-up: seed loaded next to the word card it was scanned from
    clear_scene()
    world((0.75, 0.72, 0.68, 1), 0.5)
    ground(linen_mat())
    device("dev_c", SIGNAL, "3_seed_loaded", (-3.0, 0.8, UP), (0, 0, math.radians(8)))
    seed_card((3.3, -1.0, 0), math.radians(-10))
    area("window", (-40, -10, 35), 35, 60000, (1.0, 0.96, 0.9))
    area("rim", (25, 35, 20), 20, 14000, (0.9, 0.95, 1.0))
    cam_data.dof.aperture_fstop = 3.2
    shoot("12_backup_closeup.png", (5, -23, 15), (1.2, 0, 0.8), (-1.5, 0.5, 1.7), lens=68)

if want("d"):   # writing the new seed's words onto the card
    clear_scene()
    world((0.75, 0.72, 0.68, 1), 0.5)
    ground(linen_mat())
    device("dev_d", SIGNAL, "18_backup_words", (-3.0, 0.6, UP), (0, 0, math.radians(-7)))
    seed_card((3.6, -0.8, 0), math.radians(6), "word_card_partial.png")
    area("window", (-40, -10, 35), 35, 60000, (1.0, 0.96, 0.9))
    area("rim", (25, 35, 20), 20, 14000, (0.9, 0.95, 1.0))
    cam_data.dof.aperture_fstop = 4.0
    shoot("13_backup_copy.png", (2, -20, 20), (0.8, 0, 0.8), (-1.0, 0.3, 1.7), lens=60)


def sticker(loc, rz, size=4.6):
    """The app icon as a die-cut vinyl sticker (assets/sticker.png, transparent around it)."""
    m, nt, p = node_mat("sticker")
    tex = nt.nodes.new("ShaderNodeTexImage")
    tex.image = bpy.data.images.load(os.path.join(ASSETS, "sticker.png"))
    nt.links.new(tex.outputs["Color"], p.inputs["Base Color"])
    nt.links.new(tex.outputs["Alpha"], p.inputs["Alpha"])
    p.inputs["Roughness"].default_value = 0.35
    p.inputs["Coat Weight"].default_value = 0.4
    bpy.ops.mesh.primitive_plane_add(size=size, location=(loc[0], loc[1], 0.03))
    ob = bpy.context.object
    ob.rotation_euler = (0, 0, rz)
    ob.data.materials.append(m)
    return ob


def kit_board(loc, rz, screen):
    """The board as it comes out of the box: the touch display's glass on a thin black PCB."""
    root = bpy.data.objects.new("kit_board", None)
    link(root)
    rounded_box("kb_pcb", GW - 0.06, GH - 0.06, 0.16, GR, 0.01, mat("pcb", (0.02, 0.02, 0.022, 1), rough=0.5), root, (0, 0, 0.08))
    rounded_box("kb_lcd", GW - 0.2, GH - 0.3, 0.3, 0.1, 0.0, m_metal, root, (0, 0, 0.31))
    rounded_box("kb_glass", GW, GH, GT, GR, 0.005, m_glass, root, (0, 0, 0.46 + GT / 2), top_edge=GE)
    bpy.ops.mesh.primitive_plane_add(size=1, location=(0, SCY, 0.46 + GT + 0.001))
    disp = bpy.context.object
    disp.scale = (SW, SH, 1); disp.parent = root
    disp.data.materials.append(screen_mat(screen))
    root.location = loc; root.rotation_euler = (0, 0, rz)
    return root


def kit_case(loc, rz, color):
    """The empty printed case, face down: its back with the lens opening on top."""
    shell = CASE_SRC.copy()
    link(shell)
    shell.hide_render = False; shell.hide_viewport = False
    if not shell.material_slots:
        shell.data.materials.append(None)
    shell.material_slots[0].link = 'OBJECT'
    shell.material_slots[0].material = mat("kit_pla", color, rough=0.62)
    shell.location = (loc[0], loc[1], DOWN)
    shell.rotation_euler = (0, math.pi, rz)
    return shell


def kit_camera(loc, rz):
    """The kit's OV5640 module (DC-5M21-5640-803-V1): a square base, a round lens holder on top, on its flat amber ribbon."""
    root = bpy.data.objects.new("kit_cam", None)
    link(root)
    rounded_box("kc_flex", 0.6, 2.6, 0.02, 0.05, 0.0, mat("flex", (0.55, 0.28, 0.04, 1), rough=0.35), root, (0, -1.5, 0.01))
    rounded_box("kc_block", 0.696, 0.696, 0.23, 0.04, 0.02, mat("cam_block", (0.015, 0.015, 0.015, 1), rough=0.6), root, (0, 0, 0.125))
    bpy.ops.mesh.primitive_cylinder_add(radius=0.3, depth=0.36, vertices=96, location=(0, 0, 0.42))
    barrel = bpy.context.object; barrel.parent = root; barrel.data.materials.append(m_dark)
    bpy.ops.object.shade_smooth()
    bpy.ops.mesh.primitive_uv_sphere_add(radius=0.17, segments=64, ring_count=32, location=(0, 0, 0.60))
    lens = bpy.context.object; lens.scale = (1, 1, 0.3); lens.parent = root
    lens.data.materials.append(m_lens); bpy.ops.object.shade_smooth()
    root.location = loc; root.rotation_euler = (0, 0, rz)
    return root


def plug_body(name, parent, cable_r=0.17, w=1.05, h=0.62, sleeve=0.5, shoulder=0.95, length=2.6):
    """A USB-C plug's overmold, lofted along +Y from the cable: a short strain-relief sleeve
    barely thicker than the cable, a long smooth taper up to the overmold, a rounded rectangle
    w x h (wider than the steel shell, like most cables), up to the shell."""
    bm = bmesh.new()
    rings, seg = [], 48
    ys = ([sleeve * i / 6 for i in range(7)] + [sleeve + shoulder * i / 16 for i in range(1, 17)]
          + [sleeve + shoulder + (length - sleeve - shoulder) * i / 4 for i in range(1, 5)])
    sr = cable_r * 1.3                                  # sleeve radius where it meets the shoulder
    for y in ys:
        if y <= sleeve:                                  # sleeve: round, a slight taper
            a = c = cable_r + (sr - cable_r) * (y / sleeve) ** 1.5
            n = 2.0
        else:                                            # shoulder, then the overmold
            t = min((y - sleeve) / shoulder, 1.0); t = t * t * (3 - 2 * t)
            a = sr + (w / 2 - sr) * t
            c = sr + (h / 2 - sr) * t
            n = 2 + 2.5 * t
        ring = []
        for k in range(seg):
            th = 2 * math.pi * k / seg
            ct, st = math.cos(th), math.sin(th)
            x = a * math.copysign(abs(ct) ** (2 / n), ct)
            z = c * math.copysign(abs(st) ** (2 / n), st)
            ring.append(bm.verts.new((x, y, c + z)))      # resting on the ground, in line with the cable
        rings.append(ring)
    for r0, r1 in zip(rings, rings[1:]):
        for k in range(seg):
            bm.faces.new((r0[k], r0[(k + 1) % seg], r1[(k + 1) % seg], r1[k]))
    bm.faces.new(list(reversed(rings[0]))); bm.faces.new(rings[-1])
    me = bpy.data.meshes.new(name); bm.to_mesh(me); bm.free()
    for poly in me.polygons:
        poly.use_smooth = True
    ob = bpy.data.objects.new(name, me); link(ob, parent)
    me.materials.append(m_plug)
    return ob


def loose_cable(path):
    """A USB-C cable lying loose: a plug at each end of a curve through path (XY on the ground,
    or XYZ where it crosses over itself)."""
    cu = bpy.data.curves.new("kit_cable", 'CURVE')
    cu.dimensions = '3D'
    cu.bevel_depth = 0.17
    cu.bevel_resolution = 6
    sp = cu.splines.new('BEZIER')
    sp.bezier_points.add(len(path) - 1)
    for bp, pt in zip(sp.bezier_points, path):
        bp.co = (pt[0], pt[1], pt[2] if len(pt) > 2 else 0.17)
        bp.handle_left_type = bp.handle_right_type = 'AUTO'
    ob = bpy.data.objects.new("kit_cable", cu)
    link(ob)
    cu.materials.append(m_cable)
    for (x0, y0, *_), (x1, y1, *_) in ((path[1], path[0]), (path[-2], path[-1])):
        d = Vector((x1 - x0, y1 - y0, 0)).normalized()
        rz = math.atan2(d.y, d.x) - math.pi / 2
        end = bpy.data.objects.new("kit_plug", None); link(end)
        end.location = (x1, y1, 0); end.rotation_euler = (0, 0, rz)
        # USB-C plug body as one lofted piece: round where it leaves the cable, easing into the
        # slim, flat overmold, then the steel shell
        plug_body("kit_overmold", end)
        rounded_box("kit_usbc", 0.83, 0.65, 0.25, 0.12, 0.0, m_alu, end, (0, 2.6 + 0.3, 0.31), axis='y')
    return ob


def coiled_cable(centre, head, tail, turns=3.67, r=3.2):
    """A 1 m cable coiled by hand: from the plug at head[0] through head[1:] into the coil,
    turns loops of about the same size lying on each other, each a little off round and
    off centre, like a cable coiled neatly by hand, then out through tail to the plug at tail[-1]."""
    cx, cy = centre
    a0 = math.atan2(head[-1][1] - cy, head[-1][0] - cx)
    n = int(turns * 24)
    pts = list(head)
    for i in range(1, n + 1):
        t = i / n
        a = a0 + t * turns * 2 * math.pi            # counter-clockwise: on the right side it heads up, out to its plug
        loop = t * turns
        # each loop lies just inside the last, so all show; centre and radius drift a little
        ox = 0.2 * math.sin(loop * 2.1 + 0.4)
        oy = 0.15 * math.cos(loop * 1.7 + 1.1)
        rr = r - 0.22 * loop + r * (0.02 * math.sin(loop * 2.9) + 0.012 * math.sin(3 * a + loop))
        pts.append((cx + ox + rr * math.cos(a), cy + oy + 0.95 * rr * math.sin(a), 0.17 + 0.3 * loop))
    pts += list(tail)
    return loose_cable(pts)


def die(loc, rz, size=1.6):
    """A white six-sided die, five up."""
    root = bpy.data.objects.new("kit_die", None); link(root)
    rounded_box("die_body", size, size, size, size * 0.14, size * 0.1, mat("die", (0.82, 0.80, 0.76, 1), rough=0.3, coat=0.5),
                root, (0, 0, size / 2))
    pip = mat("pip", (0.02, 0.02, 0.025, 1), rough=0.4)
    q = size * 0.27
    for x, y in ((0, 0), (q, q), (-q, q), (q, -q), (-q, -q)):
        bpy.ops.mesh.primitive_uv_sphere_add(radius=size * 0.09, segments=24, ring_count=12, location=(x, y, size + 0.005))
        o = bpy.context.object; o.scale = (1, 1, 0.35); o.parent = root
        o.data.materials.append(pip); bpy.ops.object.shade_smooth()
    root.location = (loc[0], loc[1], 0); root.rotation_euler = (0, 0, rz)
    return root


if want("e"):   # the complete kit for parts/: board, the case from the back, camera, a 1 m cable, die, blank cards, sticker
    clear_scene()
    world((0.75, 0.72, 0.68, 1), 0.5)
    ground(mat("paper_bg", (0.56, 0.53, 0.49, 1), rough=0.9))
    kit_board((-5.4, 4.6, 0), math.radians(3), "1_home")
    kit_case((0.4, 4.6, 0), math.radians(-2), SIGNAL)
    kit_camera((6.4, 6.6, 0), math.radians(-6))
    seed_card((-2.6, -3.8, 0), math.radians(4), "word_card_blank.png")
    c2 = seed_card((-2.2, -5.4, 0), math.radians(-3), "word_card_blank.png"); c2.location.z = 0.04
    sticker((6.4, -5.9), math.radians(8), size=4.0)
    coiled_cable((7.0, -0.4), [(4.4, 4.0), (4.6, 2.6)], [(9.5, 1.5, 0.95), (9.6, 2.9, 0.3), (9.5, 4.4)])
    die((-6.6, -0.6), math.radians(18))
    area("key", (-55, 30, 30), 35, 90000, (1.0, 0.97, 0.92))
    area("fill", (30, -25, 35), 25, 12000, (0.9, 0.95, 1.0))
    res = scene.render.resolution_x, scene.render.resolution_y
    scene.render.resolution_x, scene.render.resolution_y = 1400, 1500
    top_down("16_kit.png", (0.6, 0.0), 31, lens=50)
    scene.render.resolution_x, scene.render.resolution_y = res


if want("f"):   # the three parts on parts/, one picture each, in the kit picture's light and ground
    def parts_shot(fname, build, height):
        clear_scene()
        world((0.75, 0.72, 0.68, 1), 0.5)
        ground(mat("paper_bg", (0.56, 0.53, 0.49, 1), rough=0.9))
        build()
        area("key", (-55, 30, 30), 35, 90000, (1.0, 0.97, 0.92))
        area("fill", (30, -25, 35), 25, 12000, (0.9, 0.95, 1.0))
        res = scene.render.resolution_x, scene.render.resolution_y
        scene.render.resolution_x, scene.render.resolution_y = 920, 500
        top_down(fname, (0, 0), height, lens=50)
        scene.render.resolution_x, scene.render.resolution_y = res
    parts_shot("parts_board.png", lambda: kit_board((0, 0, 0), math.radians(-4), "1_home"), 22)
    parts_shot("parts_cable.png", lambda: coiled_cable((0, 0.3), [(-5.6, 1.0), (-3.4, 0.6)],
               [(2.4, -2.6, 0.9), (4.0, -2.6, 0.3), (5.6, -2.4)], turns=3.27), 29)
    parts_shot("parts_case.png", lambda: kit_case((0, 0, 0), math.radians(4), SIGNAL), 22)
