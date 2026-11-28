"""Blender: build the Holter V2 scene (device in its final layout + enclosure + cuff) with physically based materials.

Usage: blender -b --factory-startup --python build_scene.py -- <model.model> <texdir> <caja_dir> <out.blend>
Units: metres (model mm x 0.001). Object-space coordinates stay equal to the Fusion file, layout moves are object
translations, so every procedural/texture mapping below is written in the original Fusion millimetres.
"""
import sys
import os
import json
import math
import bpy
import bmesh

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import parts as P  # noqa: E402
import layout as L  # noqa: E402

argv = sys.argv[sys.argv.index("--") + 1:]
SRC, TEX, CAJA, OUT = argv[:4]
LAY = L.Layout(argv[4] if len(argv) > 4 else None)       # rigid motion of every body (reference -> final layout)


def world_matrix(m):
    """4x4 (mm) from layout.py -> Blender matrix in metres, with an exactly orthonormal rotation."""
    from mathutils import Matrix, Vector
    a = Vector((m[0][0], m[1][0], m[2][0])).normalized()
    b = Vector((m[0][1], m[1][1], m[2][1]))
    b = (b - a * b.dot(a)).normalized()
    c = a.cross(b)
    out = Matrix(((a.x, b.x, c.x, m[0][3] * 0.001), (a.y, b.y, c.y, m[1][3] * 0.001),
                  (a.z, b.z, c.z, m[2][3] * 0.001), (0, 0, 0, 1)))
    return out
S = 0.001

bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene

# ----------------------------------------------------------------------------- collections
def coll(name, parent=None):
    c = bpy.data.collections.new(name)
    (parent or scene.collection).children.link(c)
    return c


C_DEV = coll("dispositivo")
C_CASE = coll("caja")
C_CUFF = coll("brazalete")
GROUP_COLL = {}


def smooth(me, angle=30.0):
    for p in me.polygons:
        p.use_smooth = True
    me.set_sharp_from_angle(angle=math.radians(angle))


# ----------------------------------------------------------------------------- node helpers
def new_mat(name):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    nt = m.node_tree
    b = nt.nodes["Principled BSDF"]
    return m, nt, b


def pbr(name, color, metallic=0.0, rough=0.5, **kw):
    m, nt, b = new_mat(name)
    b.inputs["Base Color"].default_value = (*color, 1.0)
    b.inputs["Metallic"].default_value = metallic
    b.inputs["Roughness"].default_value = rough
    for k, v in kw.items():
        b.inputs[k].default_value = v
    m.diffuse_color = (*color, 1.0)
    return m


def node(nt, typ, **props):
    n = nt.nodes.new(typ)
    for k, v in props.items():
        setattr(n, k, v)
    return n


def link(nt, a, b):
    nt.links.new(a, b)


def obj_mm(nt):
    """Object-space position in Fusion millimetres -> (vector socket, x, y, z sockets)."""
    tc = node(nt, "ShaderNodeTexCoord")
    sc = node(nt, "ShaderNodeVectorMath", operation="SCALE")
    sc.inputs["Scale"].default_value = 1000.0
    link(nt, tc.outputs["Object"], sc.inputs[0])
    sep = node(nt, "ShaderNodeSeparateXYZ")
    link(nt, sc.outputs["Vector"], sep.inputs[0])
    return tc, sc.outputs["Vector"], sep.outputs["X"], sep.outputs["Y"], sep.outputs["Z"]


def math_node(nt, op, a, b=None):
    n = node(nt, "ShaderNodeMath", operation=op)
    for i, v in enumerate((a, b)):
        if v is None:
            continue
        if isinstance(v, (int, float)):
            n.inputs[i].default_value = v
        else:
            link(nt, v, n.inputs[i])
    return n.outputs[0]


def mix_rgb(nt, fac, a, b):
    n = node(nt, "ShaderNodeMix", data_type="RGBA")
    if isinstance(fac, (int, float)):
        n.inputs["Factor"].default_value = fac
    else:
        link(nt, fac, n.inputs["Factor"])
    for sock, v in ((n.inputs["A"], a), (n.inputs["B"], b)):
        if isinstance(v, tuple):
            sock.default_value = (*v, 1.0) if len(v) == 3 else v
        else:
            link(nt, v, sock)
    return n.outputs["Result"]


def mix_val(nt, fac, a, b):
    n = node(nt, "ShaderNodeMix", data_type="FLOAT")
    link(nt, fac, n.inputs["Factor"])
    for sock, v in ((n.inputs["A"], a), (n.inputs["B"], b)):
        if isinstance(v, (int, float)):
            sock.default_value = v
        else:
            link(nt, v, sock)
    return n.outputs["Result"]


def micro_bump(nt, b, scale=900.0, strength=0.05, detail=2.0):
    """Very fine surface break-up so highlights are never CG-perfect."""
    tc = node(nt, "ShaderNodeTexCoord")
    nz = node(nt, "ShaderNodeTexNoise")
    nz.inputs["Scale"].default_value = scale
    nz.inputs["Detail"].default_value = detail
    link(nt, tc.outputs["Object"], nz.inputs["Vector"])
    bp = node(nt, "ShaderNodeBump")
    bp.inputs["Strength"].default_value = strength
    bp.inputs["Distance"].default_value = 0.0001
    link(nt, nz.outputs["Fac"], bp.inputs["Height"])
    link(nt, bp.outputs["Normal"], b.inputs["Normal"])
    return nz


def image(nt, path, non_color=False):
    n = node(nt, "ShaderNodeTexImage")
    n.image = bpy.data.images.load(path, check_existing=True)
    n.extension = "CLIP"
    if non_color:
        n.image.colorspace_settings.name = "Non-Color"
    return n


# ----------------------------------------------------------------------------- materials: boards
ALIGN = json.load(open(os.path.join(TEX, "align.json")))


def pcb_material(name):
    al = ALIGN[name]
    m, nt, b = new_mat("pcb_" + name)
    tc, vec, X, Y, Z = obj_mm(nt)
    a_sock = {"x": X, "y": Y, "z": Z}[al["a_axis"]]
    b_sock = {"x": X, "y": Y, "z": Z}[al["b_axis"]]
    u = math_node(nt, "MULTIPLY_ADD", a_sock, al["sx"] / al["w_mm"])
    u.node.inputs[2].default_value = al["tx"] / al["w_mm"]
    v = math_node(nt, "MULTIPLY_ADD", b_sock, -al["sy"] / al["h_mm"])
    v.node.inputs[2].default_value = 1.0 - al["ty"] / al["h_mm"]
    uv = node(nt, "ShaderNodeCombineXYZ")
    link(nt, u, uv.inputs["X"])
    link(nt, v, uv.inputs["Y"])
    # which face are we on?  (object-space normal along the board normal)
    sepn = node(nt, "ShaderNodeSeparateXYZ")
    link(nt, tc.outputs["Normal"], sepn.inputs[0])
    ndir = al["n_dir"]
    ncomp = sepn.outputs[{"x": "X", "y": "Y", "z": "Z"}[ndir[1]]]
    nplus = ncomp if ndir[0] == "+" else math_node(nt, "MULTIPLY", ncomp, -1.0)
    on_plus = math_node(nt, "GREATER_THAN", nplus, 0.5)
    on_minus = math_node(nt, "LESS_THAN", nplus, -0.5)
    on_face = math_node(nt, "ADD", on_plus, on_minus)
    plus_tag, minus_tag = ("top", "bot") if al["front_faces_plus_n"] else ("bot", "top")
    tex = {}
    for tag in ("top", "bot"):
        for kind in ("col", "met", "rgh", "hgt"):
            t = image(nt, os.path.join(TEX, f"{name}_{tag}_{kind}.png"), non_color=(kind != "col"))
            link(nt, uv.outputs["Vector"], t.inputs["Vector"])
            tex[(tag, kind)] = t.outputs["Color"]
    col = mix_rgb(nt, on_plus, tex[(minus_tag, "col")], tex[(plus_tag, "col")])
    col = mix_rgb(nt, on_face, (0.30, 0.27, 0.12), col)                       # FR4 edge
    met = mix_val(nt, on_plus, tex[(minus_tag, "met")], tex[(plus_tag, "met")])
    met = math_node(nt, "MULTIPLY", met, on_face)
    rgh = mix_val(nt, on_plus, tex[(minus_tag, "rgh")], tex[(plus_tag, "rgh")])
    rgh = mix_val(nt, on_face, 0.75, rgh)
    hgt = mix_val(nt, on_plus, tex[(minus_tag, "hgt")], tex[(plus_tag, "hgt")])
    bp = node(nt, "ShaderNodeBump")
    bp.inputs["Strength"].default_value = 0.6
    bp.inputs["Distance"].default_value = 0.00004
    link(nt, hgt, bp.inputs["Height"])
    link(nt, col, b.inputs["Base Color"])
    link(nt, met, b.inputs["Metallic"])
    link(nt, rgh, b.inputs["Roughness"])
    link(nt, bp.outputs["Normal"], b.inputs["Normal"])
    b.inputs["Coat Weight"].default_value = 0.25
    b.inputs["Coat Roughness"].default_value = 0.12
    m.diffuse_color = (0.03, 0.2, 0.09, 1)
    return m


# ----------------------------------------------------------------------------- materials: generic by source colour
def make_palette():
    pal = {}
    tin = pbr("metal_estano", (0.80, 0.80, 0.78), 1.0, 0.28)
    steel = pbr("metal_acero", (0.62, 0.63, 0.65), 1.0, 0.32)
    gold = pbr("metal_oro", (1.0, 0.72, 0.30), 1.0, 0.22)
    blk = pbr("plastico_negro", (0.012, 0.012, 0.014), 0.0, 0.38)
    micro_bump(blk.node_tree, blk.node_tree.nodes["Principled BSDF"], 1400, 0.08)
    pal["#D2D1C7FF"] = tin
    pal["#A0A0A0FF"] = steel
    pal["#CAD1EEFF"] = steel
    pal["#EBEFF2FF"] = pbr("metal_usb", (0.78, 0.79, 0.80), 1.0, 0.22)
    pal["#B0A998FF"] = pbr("metal_terminal", (0.70, 0.68, 0.62), 1.0, 0.35)
    pal["#818181FF"] = steel
    pal["#E7C271FF"] = gold
    pal["#DBBC7EFF"] = gold
    pal["#FFCF80FF"] = gold
    pal["#FFCE7FFF"] = pbr("metal_clip", (0.95, 0.80, 0.50), 1.0, 0.30)
    pal["#262525FF"] = blk
    pal["#1E1E1EFF"] = blk
    pal["#151618FF"] = blk
    pal["#404040FF"] = pbr("plastico_portapilas", (0.018, 0.018, 0.02), 0.0, 0.5)
    pal["#5B338AFF"] = pbr("mascara_morada", (0.10, 0.02, 0.22), 0.0, 0.3, **{"Coat Weight": 0.3})
    pal["#0000C0FF"] = pbr("mascara_azul", (0.01, 0.03, 0.30), 0.0, 0.3, **{"Coat Weight": 0.3})
    pal["#0000FFFF"] = pbr("azul", (0.02, 0.05, 0.6), 0.0, 0.35)
    pal["#2367B9FF"] = pbr("funda_electrolitico", (0.02, 0.10, 0.35), 0.0, 0.25, **{"Coat Weight": 0.4})
    pal["#614537FF"] = pbr("ceramica_mlcc", (0.22, 0.13, 0.08), 0.0, 0.45)
    pal["#E4E3CFFF"] = pbr("ceramica_blanca", (0.80, 0.78, 0.68), 0.0, 0.5)
    pal["#E1B57DFF"] = pbr("resistencia_tht", (0.62, 0.42, 0.20), 0.0, 0.35, **{"Coat Weight": 0.3})
    pal["#CE6D26FF"] = pbr("naranja", (0.75, 0.22, 0.03), 0.0, 0.5)
    pal["#7C3C04FF"] = pbr("flex_poliimida", (0.45, 0.14, 0.01), 0.0, 0.25, **{"Coat Weight": 0.5})
    pal["#051405FF"] = pbr("vidrio_oled_borde", (0.004, 0.006, 0.004), 0.0, 0.08)
    pal["#808080FF"] = pbr("gris", (0.2, 0.2, 0.2), 0.0, 0.4)
    pal["#B2190DFF"] = pbr("rojo", (0.5, 0.02, 0.01), 0.0, 0.3)
    pal["#507C69FF"] = pbr("pcb_liso", (0.03, 0.2, 0.09), 0.0, 0.35)
    return pal


def mat_led(on):
    m, nt, b = new_mat("led_rojo_on" if on else "led_rojo_off")
    b.inputs["Base Color"].default_value = (0.85, 0.02, 0.01, 1)
    b.inputs["Roughness"].default_value = 0.12
    b.inputs["Transmission Weight"].default_value = 0.75
    b.inputs["IOR"].default_value = 1.5
    b.inputs["Subsurface Weight"].default_value = 0.0
    b.inputs["Emission Color"].default_value = (1.0, 0.03, 0.01, 1)
    b.inputs["Emission Strength"].default_value = 1.6 if on else 0.0
    return m


def mat_oled_screen():
    m, nt, b = new_mat("oled_pantalla")
    tc, vec, X, Y, Z = obj_mm(nt)
    u = math_node(nt, "MULTIPLY_ADD", X, 1.0 / 20.74)
    u.node.inputs[2].default_value = -17.63 / 20.74
    v = math_node(nt, "MULTIPLY_ADD", Y, 1.0 / 9.86)
    v.node.inputs[2].default_value = -20.65 / 9.86
    uv = node(nt, "ShaderNodeCombineXYZ")
    link(nt, u, uv.inputs["X"])
    link(nt, v, uv.inputs["Y"])
    t = image(nt, os.path.join(TEX, "oled.png"))
    t.interpolation = "Closest"
    link(nt, uv.outputs["Vector"], t.inputs["Vector"])
    b.inputs["Base Color"].default_value = (0.002, 0.002, 0.003, 1)
    b.inputs["Roughness"].default_value = 0.06
    link(nt, t.outputs["Color"], b.inputs["Emission Color"])
    b.inputs["Emission Strength"].default_value = 9.0
    return m


def mat_charger():
    m, nt, b = new_mat("modulo_cargador")
    tc, vec, X, Y, Z = obj_mm(nt)
    is_pcb = math_node(nt, "GREATER_THAN", Z, 22.80)
    link(nt, mix_rgb(nt, is_pcb, (0.72, 0.73, 0.75), (0.01, 0.02, 0.10)), b.inputs["Base Color"])
    link(nt, math_node(nt, "SUBTRACT", 1.0, is_pcb), b.inputs["Metallic"])
    link(nt, mix_val(nt, is_pcb, 0.22, 0.3), b.inputs["Roughness"])
    b.inputs["Coat Weight"].default_value = 0.25
    return m


def mat_pump():
    """Mini air pump: glass-filled black pump head (nozzle side) + brushed steel motor can."""
    m, nt, b = new_mat("bomba")
    tc, vec, X, Y, Z = obj_mm(nt)
    is_can = math_node(nt, "GREATER_THAN", X, 52.0)
    seam = math_node(nt, "MULTIPLY", math_node(nt, "GREATER_THAN", X, 51.2), math_node(nt, "LESS_THAN", X, 52.0))
    cap = math_node(nt, "GREATER_THAN", X, 86.6)
    # brushed look: noise stretched around the circumference
    mp = node(nt, "ShaderNodeMapping")
    mp.inputs["Scale"].default_value = (1.0, 60.0, 60.0)
    link(nt, tc.outputs["Object"], mp.inputs["Vector"])
    nz = node(nt, "ShaderNodeTexNoise")
    nz.inputs["Scale"].default_value = 420.0
    nz.inputs["Detail"].default_value = 3.0
    link(nt, mp.outputs["Vector"], nz.inputs["Vector"])
    can_rgh = math_node(nt, "MULTIPLY_ADD", nz.outputs["Fac"], 0.18)
    can_rgh.node.inputs[2].default_value = 0.22
    col = mix_rgb(nt, is_can, (0.015, 0.015, 0.017), (0.60, 0.61, 0.63))
    col = mix_rgb(nt, seam, col, (0.004, 0.004, 0.004))
    col = mix_rgb(nt, cap, col, (0.30, 0.30, 0.31))
    link(nt, col, b.inputs["Base Color"])
    link(nt, math_node(nt, "MULTIPLY", is_can, math_node(nt, "SUBTRACT", 1.0, seam)), b.inputs["Metallic"])
    link(nt, mix_val(nt, is_can, 0.45, can_rgh), b.inputs["Roughness"])
    bp = node(nt, "ShaderNodeBump")
    bp.inputs["Strength"].default_value = 0.06
    bp.inputs["Distance"].default_value = 0.0001
    link(nt, nz.outputs["Fac"], bp.inputs["Height"])
    link(nt, bp.outputs["Normal"], b.inputs["Normal"])
    return m


def mat_cell():
    """18650 cell: PVC shrink wrap with bare steel end caps."""
    m, nt, b = new_mat("celda_18650")
    tc, vec, X, Y, Z = obj_mm(nt)
    wrap = math_node(nt, "MULTIPLY", math_node(nt, "GREATER_THAN", X, 12.3), math_node(nt, "LESS_THAN", X, 76.5))
    ring = math_node(nt, "MULTIPLY", math_node(nt, "GREATER_THAN", X, 12.3), math_node(nt, "LESS_THAN", X, 15.3))
    col = mix_rgb(nt, wrap, (0.68, 0.69, 0.70), (0.025, 0.11, 0.13))
    col = mix_rgb(nt, ring, col, (0.82, 0.82, 0.80))
    link(nt, col, b.inputs["Base Color"])
    link(nt, math_node(nt, "SUBTRACT", 1.0, wrap), b.inputs["Metallic"])
    link(nt, mix_val(nt, wrap, 0.3, 0.2), b.inputs["Roughness"])
    b.inputs["Coat Weight"].default_value = 0.35
    b.inputs["Coat Roughness"].default_value = 0.08
    return m


def mat_silicone():
    m, nt, b = new_mat("manguera_silicona")
    b.inputs["Base Color"].default_value = (0.86, 0.87, 0.84, 1)
    b.inputs["Roughness"].default_value = 0.28
    b.inputs["Subsurface Weight"].default_value = 1.0
    b.inputs["Subsurface Radius"].default_value = (1.0, 1.0, 1.0)
    b.inputs["Subsurface Scale"].default_value = 0.004
    b.inputs["Transmission Weight"].default_value = 0.25
    b.inputs["Coat Weight"].default_value = 0.2
    return m


def mat_fabric():
    m, nt, b = new_mat("brazalete_nylon")
    tc, vec, X, Y, Z = obj_mm(nt)
    w1 = node(nt, "ShaderNodeTexWave", wave_type="BANDS", bands_direction="X")
    w1.inputs["Scale"].default_value = 9.0
    w1.inputs["Distortion"].default_value = 0.4
    w1.inputs["Detail"].default_value = 1.0
    link(nt, vec, w1.inputs["Vector"])
    # second thread direction follows the circumference: angle around the cuff axis
    ang = node(nt, "ShaderNodeMath", operation="ARCTAN2")
    link(nt, math_node(nt, "SUBTRACT", Z, -65.0), ang.inputs[0])
    link(nt, math_node(nt, "SUBTRACT", Y, 24.0), ang.inputs[1])
    cv = node(nt, "ShaderNodeCombineXYZ")
    link(nt, math_node(nt, "MULTIPLY", ang.outputs[0], 52.0), cv.inputs["X"])
    w2 = node(nt, "ShaderNodeTexWave", wave_type="BANDS", bands_direction="X")
    w2.inputs["Scale"].default_value = 9.0
    w2.inputs["Distortion"].default_value = 0.4
    link(nt, cv.outputs["Vector"], w2.inputs["Vector"])
    weave = math_node(nt, "MULTIPLY", w1.outputs["Fac"], w2.outputs["Fac"])
    bp = node(nt, "ShaderNodeBump")
    bp.inputs["Strength"].default_value = 0.55
    bp.inputs["Distance"].default_value = 0.00025
    link(nt, weave, bp.inputs["Height"])
    link(nt, bp.outputs["Normal"], b.inputs["Normal"])
    link(nt, mix_rgb(nt, weave, (0.012, 0.016, 0.028), (0.03, 0.04, 0.065)), b.inputs["Base Color"])
    b.inputs["Roughness"].default_value = 0.85
    b.inputs["Sheen Weight"].default_value = 0.6
    b.inputs["Sheen Roughness"].default_value = 0.4
    return m


def mat_case():
    m, nt, b = new_mat("caja_policarbonato")
    b.inputs["Base Color"].default_value = (0.80, 0.80, 0.78, 1)
    b.inputs["Roughness"].default_value = 0.42
    b.inputs["Subsurface Weight"].default_value = 0.08
    b.inputs["Subsurface Radius"].default_value = (1.0, 1.0, 1.0)
    b.inputs["Subsurface Scale"].default_value = 0.002
    b.inputs["Coat Weight"].default_value = 0.08
    micro_bump(nt, b, 2600.0, 0.035, 3.0)
    m.diffuse_color = (0.8, 0.8, 0.78, 1)
    return m


def mat_overlay():
    m, nt, b = new_mat("overlay_ahumado")
    b.inputs["Base Color"].default_value = (0.20, 0.20, 0.22, 1)
    b.inputs["Roughness"].default_value = 0.04
    b.inputs["Transmission Weight"].default_value = 1.0
    b.inputs["IOR"].default_value = 1.49
    b.inputs["Coat Weight"].default_value = 0.5
    b.inputs["Coat Roughness"].default_value = 0.02
    m.diffuse_color = (0.02, 0.02, 0.025, 1)
    return m


PAL = make_palette()
M = dict(
    pcb={n: pcb_material(n) for n in ALIGN},
    led_on=mat_led(True), led_off=mat_led(False), oled=mat_oled_screen(), charger=mat_charger(), pump=mat_pump(),
    cell=mat_cell(), hose=mat_silicone(), fabric=mat_fabric(), case=mat_case(), overlay=mat_overlay(),
    oled_glass=pbr("oled_vidrio", (0.003, 0.003, 0.004), 0.0, 0.05, **{"Coat Weight": 0.6, "Coat Roughness": 0.02}),
    port=pbr("conector_aire_aluminio", (0.78, 0.79, 0.80), 1.0, 0.38),
    valve=pbr("valvula_acero", (0.55, 0.56, 0.58), 1.0, 0.34),
    sensor=pbr("sensor_presion", (0.014, 0.014, 0.016), 0.0, 0.42),
    jack=pbr("jack_plastico", (0.03, 0.03, 0.035), 0.0, 0.45),
    button=pbr("boton_silicona", (0.10, 0.105, 0.11), 0.0, 0.55, **{"Sheen Weight": 0.3}),
    screw=pbr("tornillo_pavonado", (0.03, 0.03, 0.032), 1.0, 0.36),
)
micro_bump(M["port"].node_tree, M["port"].node_tree.nodes["Principled BSDF"], 3000, 0.05)
micro_bump(M["sensor"].node_tree, M["sensor"].node_tree.nodes["Principled BSDF"], 1500, 0.08)

BOARD_OF = {"97": "principal", "53": "interfaz", "15": "bateria"}
OLED_GLASS = {"277", "327", "355", "371", "375", "383", "275"}
WHOLE = {"419": "pump", "423": "hose", "425": "port", "427": "sensor", "429": "valve", "415": "cell", "417": "cell",
         "421": "fabric", "17": "charger", "389": "oled", "321": "jack"}

# ----------------------------------------------------------------------------- device bodies
import xml.etree.ElementTree as ET  # noqa: E402

NS_C = "{http://schemas.microsoft.com/3dmanufacturing/core/2015/02}"
NS_M = "{http://schemas.microsoft.com/3dmanufacturing/material/2015/02}"
root = ET.parse(SRC).getroot()
res = root.find(NS_C + "resources")
colorgroups = {cg.get("id"): [c.get("color") for c in cg.findall(NS_M + "color")] for cg in res.findall(NS_M + "colorgroup")}
geo = P.load(SRC)

for o in res.findall(NS_C + "object"):
    mesh_el = o.find(NS_C + "mesh")
    if mesh_el is None:
        continue
    oid, name = o.get("id"), o.get("name")
    p = geo[oid]
    grp = P.group_of(oid, p)
    faces, fcols = [], []
    for t in mesh_el.find(NS_C + "triangles"):
        faces.append((int(t.get("v1")), int(t.get("v2")), int(t.get("v3"))))
        pid, p1 = t.get("pid"), t.get("p1")
        if pid is None:
            pid, p1 = o.get("pid"), o.get("pindex")
        fcols.append(colorgroups[pid][int(p1 or 0)] if pid in colorgroups else "#A0A0A0FF")
    me = bpy.data.meshes.new(f"{grp}_{oid}")
    me.from_pydata([tuple(float(c) * S for c in v) for v in p["v"]], [], faces)
    if oid in BOARD_OF:
        me.materials.append(M["pcb"][BOARD_OF[oid]])
    elif oid in WHOLE:
        me.materials.append(M[WHOLE[oid]])
    elif oid in OLED_GLASS:
        me.materials.append(M["oled_glass"])
    else:
        slots = {}
        for c in fcols:
            if c not in slots:
                slots[c] = len(slots)
                mat = PAL.get(c) or PAL["#A0A0A0FF"]
                if oid in ("19", "21") and c == "#B2190DFF":
                    mat = M["led_on"] if oid == "19" else M["led_off"]
                me.materials.append(mat)
        me.polygons.foreach_set("material_index", [slots[c] for c in fcols])
    me.update()
    smooth(me)
    ob = bpy.data.objects.new(f"{grp}__{oid}_{name}", me)
    ob["grupo"] = grp
    ob["src_id"] = oid
    ob.matrix_world = world_matrix(LAY.body_matrix(oid, grp))
    if grp == "brazalete":
        C_CUFF.objects.link(ob)
    else:
        if grp not in GROUP_COLL:
            GROUP_COLL[grp] = coll(grp, C_DEV)
        GROUP_COLL[grp].objects.link(ob)

# hose coupling (added part)
c = L.COUPLING
bm = bmesh.new()
N = 64
rings = []
for x, r in ((c["x0"], c["r_out"]), (c["x1"], c["r_out"]), (c["x1"], c["r_in"]), (c["x0"], c["r_in"])):
    rings.append([bm.verts.new((x * S, (c["axis_y"] + r * math.cos(2 * math.pi * i / N)) * S,
                                (c["axis_z"] + r * math.sin(2 * math.pi * i / N)) * S)) for i in range(N)])
for k in range(4):
    a, b2 = rings[k], rings[(k + 1) % 4]
    for i in range(N):
        bm.faces.new((a[i], a[(i + 1) % N], b2[(i + 1) % N], b2[i]))
me = bpy.data.meshes.new("manguera_acople")
bm.to_mesh(me)
bm.free()
me.materials.append(M["hose"])
smooth(me)
ob = bpy.data.objects.new("manguera__acople", me)
ob["grupo"] = "manguera"
ob.matrix_world = world_matrix(LAY.group_matrix("manguera"))
GROUP_COLL["manguera"].objects.link(ob)

# ----------------------------------------------------------------------------- printed parts
for nm, mat in (("base", "case"), ("tapa", "case"), ("boton_izq", "button"), ("boton_der", "button"),
                ("overlay", "overlay"), ("tornillos_base", "screw"), ("tornillos_tapa", "screw")):
    bpy.ops.wm.stl_import(filepath=os.path.join(CAJA, nm + ".stl"), global_scale=S)
    ob = bpy.context.selected_objects[0]
    ob.name = "caja__" + nm
    ob["grupo"] = "caja"
    bm = bmesh.new()
    bm.from_mesh(ob.data)
    bmesh.ops.remove_doubles(bm, verts=bm.verts, dist=1e-7)
    bm.to_mesh(ob.data)
    bm.free()
    ob.data.materials.clear()
    ob.data.materials.append(M[mat])
    smooth(ob.data, 28.0)
    for cc in ob.users_collection:
        cc.objects.unlink(ob)
    C_CASE.objects.link(ob)

bpy.ops.file.pack_all()
bpy.ops.wm.save_as_mainfile(filepath=OUT)
print("scene saved:", OUT, "objects:", len(bpy.data.objects))
