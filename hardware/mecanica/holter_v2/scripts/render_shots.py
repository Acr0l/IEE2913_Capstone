"""Blender: render one named shot of the Holter V2 scene.

Usage: blender -b holter_scene.blend --python render_shots.py -- <shot> <out.png> <width> <height> <samples>
                                                                   [--body <bodies.blend>] [--save <shot.blend>]
Shots: interior_hero, interior_lado, interior_explotado, interior_macro, caja_abierta, final_estudio, final_persona
All positions below are in the Fusion millimetre frame (x = arm axis, +z = lid, front of the display = -y).
"""
import sys
import math
import bpy
import numpy as np
from mathutils import Vector, Matrix

argv = sys.argv[sys.argv.index("--") + 1:]
SHOT, OUT, W, H, SAMPLES = argv[0], argv[1], int(argv[2]), int(argv[3]), int(argv[4])
BODY = argv[argv.index("--body") + 1] if "--body" in argv else None
SAVE = argv[argv.index("--save") + 1] if "--save" in argv else None
# --anim N : render N frames of an animated shot (video_*); OUT is then a folder that receives f_0001.png ...
FRAMES = int(argv[argv.index("--anim") + 1]) if "--anim" in argv else 0
S = 0.001
sc = bpy.context.scene
ROOT = None            # set when the device is mounted on the person


def mm(v):
    return Vector(v) * S


def W2(p_mm):
    """Device millimetres -> world metres (through the root transform when mounted on the arm)."""
    p = mm(p_mm)
    return ROOT.matrix_world @ p if ROOT else p


def Wdir(d):
    d = Vector(d).normalized()
    return (ROOT.matrix_world.to_3x3() @ d).normalized() if ROOT else d


# ----------------------------------------------------------------------------- engine
def setup_engine():
    sc.render.engine = "CYCLES"
    try:
        p = bpy.context.preferences.addons["cycles"].preferences
        p.compute_device_type = "OPTIX"
        p.get_devices()
        for d in p.devices:
            d.use = d.type == "OPTIX"
        sc.cycles.device = "GPU"
    except Exception as e:
        print("GPU no disponible, uso CPU:", e)
    c = sc.cycles
    c.samples = SAMPLES
    c.use_adaptive_sampling = True
    c.adaptive_threshold = 0.01 if SAMPLES >= 256 else 0.03
    c.use_denoising = True
    try:
        c.denoiser = "OPENIMAGEDENOISE"
        c.denoising_use_gpu = True
    except Exception:
        pass
    c.max_bounces = 10
    c.transmission_bounces = 10
    c.glossy_bounces = 6
    c.sample_clamp_indirect = 8.0
    c.caustics_reflective = False
    c.caustics_refractive = False
    sc.render.resolution_x, sc.render.resolution_y = W, H
    sc.render.resolution_percentage = 100
    sc.render.film_transparent = False
    sc.render.image_settings.file_format = "PNG"
    sc.render.image_settings.color_depth = "16"
    vs = sc.view_settings
    vs.view_transform = "AgX"
    for look in ("AgX - Medium High Contrast", "Medium High Contrast", "AgX - Base Contrast", "None"):
        try:
            vs.look = look
            break
        except Exception:
            continue
    vs.exposure = 0.0
    sc.render.filepath = OUT


def world(center=(0.012, 0.013, 0.016), edge=(0.0015, 0.0015, 0.002), ambient=(0.02, 0.022, 0.028), strength=1.0, cx=0.5, cy=0.5, radius=0.75):
    """Dark studio: a soft radial glow seen only by the camera, a dim ambient for everything else."""
    w = bpy.data.worlds.new("estudio")
    sc.world = w
    w.use_nodes = True
    nt = w.node_tree
    nt.nodes.clear()
    out = nt.nodes.new("ShaderNodeOutputWorld")
    bg_cam = nt.nodes.new("ShaderNodeBackground")
    bg_amb = nt.nodes.new("ShaderNodeBackground")
    bg_amb.inputs["Color"].default_value = (*ambient, 1)
    bg_amb.inputs["Strength"].default_value = strength
    mixs = nt.nodes.new("ShaderNodeMixShader")
    lp = nt.nodes.new("ShaderNodeLightPath")
    tc = nt.nodes.new("ShaderNodeTexCoord")
    mp = nt.nodes.new("ShaderNodeMapping")
    mp.inputs["Location"].default_value = (-cx, -cy, 0)
    grad = nt.nodes.new("ShaderNodeTexGradient")
    grad.gradient_type = "SPHERICAL"
    sca = nt.nodes.new("ShaderNodeVectorMath")
    sca.operation = "SCALE"
    sca.inputs["Scale"].default_value = 1.0 / radius
    ramp = nt.nodes.new("ShaderNodeValToRGB")
    ramp.color_ramp.interpolation = "EASE"
    ramp.color_ramp.elements[0].color = (*edge, 1)
    ramp.color_ramp.elements[1].color = (*center, 1)
    nt.links.new(tc.outputs["Window"], mp.inputs["Vector"])
    nt.links.new(mp.outputs["Vector"], sca.inputs[0])
    nt.links.new(sca.outputs["Vector"], grad.inputs["Vector"])
    nt.links.new(grad.outputs["Fac"], ramp.inputs["Fac"])
    nt.links.new(ramp.outputs["Color"], bg_cam.inputs["Color"])
    nt.links.new(lp.outputs["Is Camera Ray"], mixs.inputs["Fac"])
    nt.links.new(bg_amb.outputs["Background"], mixs.inputs[1])
    nt.links.new(bg_cam.outputs["Background"], mixs.inputs[2])
    nt.links.new(mixs.outputs["Shader"], out.inputs["Surface"])


def area(name, pos, target, size, power, color=(1, 1, 1), spread=180.0, world_space=False):
    """Soft box. pos/target in device mm unless world_space (metres)."""
    L = bpy.data.lights.new(name, "AREA")
    L.shape = "RECTANGLE"
    L.size, L.size_y = size[0] * S if not world_space else size[0], size[1] * S if not world_space else size[1]
    L.energy = power
    L.color = color
    L.spread = math.radians(spread)
    ob = bpy.data.objects.new(name, L)
    sc.collection.objects.link(ob)
    p = Vector(pos) if world_space else W2(pos)
    t = Vector(target) if world_space else W2(target)
    ob.location = p
    ob.rotation_euler = (t - p).to_track_quat("-Z", "Y").to_euler()
    ob.visible_camera = False
    return ob


def camera(pos, target, lens=85.0, fstop=8.0, focus=None, roll=0.0, world_space=False, up=None):
    cam = bpy.data.objects.new("camara", bpy.data.cameras.new("camara"))
    sc.collection.objects.link(cam)
    sc.camera = cam
    p = Vector(pos) if world_space else W2(pos)
    t = Vector(target) if world_space else W2(target)
    f = (Vector(focus) if world_space else W2(focus)) if focus is not None else t
    cam.location = p
    fwd = (t - p).normalized()
    upv = Vector(up).normalized() if up is not None else Vector((0, 0, 1))
    right = fwd.cross(upv).normalized()
    upv = right.cross(fwd).normalized()
    rot = Matrix((right, upv, -fwd)).transposed()
    if roll:
        rot = Matrix.Rotation(math.radians(roll), 3, fwd) @ rot
    cam.rotation_euler = rot.to_euler()
    cam.data.lens = lens
    cam.data.sensor_width = 36.0
    cam.data.clip_start = 0.005
    cam.data.clip_end = 50.0
    cam.data.dof.use_dof = fstop is not None
    if fstop is not None:
        cam.data.dof.aperture_fstop = fstop
        cam.data.dof.focus_distance = (f - p).dot(fwd)
        cam.data.dof.aperture_blades = 9
    return cam


def orbit(target, dist, az, el):
    az, el = math.radians(az), math.radians(el)
    d = Vector((math.cos(el) * math.cos(az), math.cos(el) * math.sin(az), math.sin(el)))
    return tuple(Vector(target) + d * dist)


def floor(z_mm, rough=0.22, color=(0.006, 0.006, 0.007)):
    me = bpy.data.meshes.new("piso")
    s = 3.0
    me.from_pydata([(-s, -s, 0), (s, -s, 0), (s, s, 0), (-s, s, 0)], [], [(0, 1, 2, 3)])
    ob = bpy.data.objects.new("piso", me)
    sc.collection.objects.link(ob)
    ob.location = (0, 0, z_mm * S)
    m = bpy.data.materials.new("piso_oscuro")
    m.use_nodes = True
    b = m.node_tree.nodes["Principled BSDF"]
    b.inputs["Base Color"].default_value = (*color, 1)
    b.inputs["Roughness"].default_value = rough
    b.inputs["Coat Weight"].default_value = 0.3
    me.materials.append(m)
    return ob


# ----------------------------------------------------------------------------- scene helpers
def objs(pred):
    return [o for o in sc.objects if o.type == "MESH" and "grupo" in o and pred(o)]


def show_only(pred):
    for o in sc.objects:
        if o.type == "MESH" and "grupo" in o:
            o.hide_render = not pred(o)


def move(pred, d_mm):
    for o in objs(pred):
        o.location = o.location + mm(d_mm)


def is_dev(o):
    return o["grupo"] not in ("caja", "brazalete")


def name_has(*subs):
    return lambda o: any(s in o.name for s in subs)


LID_PARTS = ("caja__tapa", "caja__overlay", "caja__boton", "caja__tornillos_tapa")


def set_emission(mat_name, strength):
    m = bpy.data.materials.get(mat_name)
    if m:
        m.node_tree.nodes["Principled BSDF"].inputs["Emission Strength"].default_value = strength


# ----------------------------------------------------------------------------- shots: interior
# World millimetres of the final (curved) layout.  Handy landmarks:
#   pump axis (y -18.8, z 7) . hose apex (19, 35) . OLED centre (28, 51.4, 29.4) . cuff centre (44, 24, -60)
#   the case runs from x = -5.3 (air-port end) to x = 92.8 (USB / jack end)
N_MAIN = (0.0, -0.2588, 0.9659)      # normal of the main board
N_IF = (0.0, 0.2164, 0.9763)         # normal of the interface board
CASE_C = (43.7, 21.0, 3.0)           # middle of the enclosure


def along(n, d):
    return tuple(c * d for c in n)


def studio_dark(target, cam_az, dist=450.0, scale=1.0, key=1.0, rim=1.0):
    """Low-key kit placed relative to the camera azimuth so no soft box mirrors straight into the lens.

    Power grows with dist^2 so the exposure stays the same when the kit is pulled back for bigger subjects.
    """
    k = scale * (dist / 450.0) ** 2
    sz = dist / 450.0
    area("key", orbit(target, dist, cam_az - 48, 52), target, (380 * sz, 280 * sz), 2.6 * k * key, (1.0, 0.97, 0.93), 110)
    area("rim_frio", orbit(target, dist * 1.05, cam_az + 150, 56), target, (620 * sz, 110 * sz), 6.0 * k * rim, (0.70, 0.83, 1.0), 85)
    area("rim_cal", orbit(target, dist, cam_az - 118, 14), target, (300 * sz, 80 * sz), 1.7 * k * rim, (1.0, 0.80, 0.58), 80)
    area("contra", orbit(target, dist * 1.1, cam_az + 100, 24), target, (260 * sz, 70 * sz), 1.4 * k * rim, (0.78, 0.88, 1.0), 70)
    area("relleno", orbit(target, dist * 1.3, cam_az + 22, 6), target, (500 * sz, 400 * sz), 0.22 * k, (0.80, 0.86, 1.0), 180)


def shot_interior_hero():
    show_only(is_dev)
    c = (38, 20, 9)
    az = -56
    world(center=(0.030, 0.032, 0.040), radius=0.8)
    studio_dark(c, az, dist=480)
    camera(orbit(c, 500, az, 31), (38, 20, 8), lens=95, fstop=11, focus=(34, 10, 25))


def shot_interior_lado():
    show_only(is_dev)
    c = (38, 20, 9)
    az = -126
    world(center=(0.030, 0.032, 0.040), radius=0.8)
    studio_dark(c, az, dist=480)
    camera(orbit(c, 500, az, 29), (38, 20, 8), lens=95, fstop=11, focus=(20, 5, 20))


def shot_interior_explotado():
    show_only(is_dev)
    move(lambda o: o["grupo"] == "interfaz", along(N_IF, 38))
    move(lambda o: o["grupo"] in ("bomba", "manguera", "valvula", "salida"), (0, -46, 8))
    move(lambda o: o["grupo"] == "bateria", (0, 36, -20))
    move(lambda o: o["grupo"] == "cargador", (38, 0, 24))
    move(name_has("principal__3_", "principal__1_"), along(N_MAIN, 15))      # nRF52840 lifted off its headers
    move(name_has("principal__427_"), along(N_MAIN, 20))                     # pressure sensor
    c = (44, 16, 14)
    az = -60
    world(center=(0.030, 0.032, 0.040), radius=0.9)
    studio_dark(c, az, dist=640)
    camera(orbit(c, 740, az, 32), (44, 16, 13), lens=85, fstop=13, focus=(36, 10, 30))


def shot_interior_macro():
    show_only(is_dev)
    c = (30, 50, 30)
    az = -108
    world(center=(0.020, 0.022, 0.028), radius=0.9)
    studio_dark(c, az, dist=380, key=0.8)
    camera(orbit(c, 200, az, 52), (34, 49, 27), lens=100, fstop=3.2, focus=(28, 51.4, 29.5))


# ----------------------------------------------------------------------------- shots: enclosure
def lid_side(o):
    """Everything that comes off with the lid: the lid itself, the interface board and the charger hang from it."""
    return o["grupo"] in ("interfaz", "cargador") or any(s in o.name for s in LID_PARTS)


def no_cuff(o):
    return o["grupo"] != "brazalete"


def case_view(az, el, dist=700.0, with_cuff=False, target=CASE_C, lens=85.0, light=0.6, focus=None, rim=1.0):
    show_only((lambda o: True) if with_cuff else no_cuff)
    world(center=(0.030, 0.032, 0.040), radius=0.85)
    studio_dark(target, az, dist=620, scale=light, rim=rim)
    camera(orbit(target, dist, az, el), target, lens=lens, fstop=11, focus=focus or target)


def shot_caja_abierta():
    show_only(no_cuff)
    move(lid_side, (0, 0, 64))
    c = (43, 21, 30)
    az = -58
    world(center=(0.030, 0.032, 0.040), radius=0.9)
    studio_dark(c, az, dist=660, scale=0.62)
    camera(orbit(c, 800, az, 30), (43, 21, 26), lens=85, fstop=13, focus=(36, 0, 20))


def shot_caja_frente():
    case_view(-52, 27, focus=(40, 0, 25))                    # USB-C / jack end, pump lobe in front


def shot_caja_conector():
    case_view(-136, 22, focus=(-6, -18, 7))                  # air-port end, the connector sticking out


def shot_caja_atras():
    case_view(58, 27, focus=(50, 60, 20))                    # battery flank and display deck


def shot_caja_cenital():
    # the back lights are turned down: from above they would mirror in the smoked overlay and hide the display
    case_view(-90, 66, dist=640, target=(43.7, 24, 10), focus=(43.7, 40, 32), rim=0.12)


def shot_caja_perfil():
    """Along the arm: how the section follows the cuff."""
    case_view(-3, 3, dist=1050, with_cuff=True, target=(43.7, 22, -24), lens=110, focus=(92, 24, 0), light=0.9)


def shot_caja_silla():
    """From below, without the cuff: the saddle that sits on it."""
    show_only(no_cuff)
    az = -62
    world(center=(0.030, 0.032, 0.040), radius=0.85)
    studio_dark(CASE_C, az, dist=620, scale=0.6)
    area("bajo", orbit(CASE_C, 520, az - 20, -50), CASE_C, (500, 400), 4.0, (0.9, 0.93, 1.0), 140)
    camera(orbit(CASE_C, 700, az, -34), CASE_C, lens=85, fstop=11, focus=(40, 0, -15))


def shot_final_estudio():
    show_only(lambda o: True)
    c = (44, 24, -32)
    az = -57
    world(center=(0.030, 0.032, 0.040), radius=0.85)
    studio_dark((44, 22, 12), az, dist=720, scale=0.6)
    floor(-110.3)
    camera(orbit(c, 1080, az, 27), (44, 24, -36), lens=85, fstop=11, focus=(40, -10, 25))


# ----------------------------------------------------------------------------- animations
def turntable(target, frames, turns=1.0):
    """Parent camera and lights to a pivot at `target` and spin it: a turntable with studio light fixed to the lens."""
    piv = bpy.data.objects.new("giro", None)
    sc.collection.objects.link(piv)
    piv.location = W2(target)
    bpy.context.view_layer.update()
    for o in list(sc.objects):
        if o.type in ("LIGHT", "CAMERA"):
            mw = o.matrix_world.copy()
            o.parent = piv
            o.matrix_parent_inverse = piv.matrix_world.inverted()
            o.matrix_world = mw
    prefs = bpy.context.preferences.edit
    old = prefs.keyframe_new_interpolation_type
    prefs.keyframe_new_interpolation_type = "LINEAR"
    piv.rotation_euler = (0, 0, 0)
    piv.keyframe_insert("rotation_euler", frame=1)
    piv.rotation_euler = (0, 0, 2 * math.pi * turns)
    piv.keyframe_insert("rotation_euler", frame=frames + 1)          # frame N+1 = frame 1: a seamless loop
    prefs.keyframe_new_interpolation_type = old
    return piv


def slide(pred, offset, f0, f1):
    """Objects start displaced by `offset` (mm), hold until f0 and ease into place at f1."""
    prefs = bpy.context.preferences.edit
    old = prefs.keyframe_new_interpolation_type
    prefs.keyframe_new_interpolation_type = "BEZIER"
    for o in objs(pred):
        home = o.location.copy()
        o.location = home + mm(offset)
        o.keyframe_insert("location", frame=1)
        o.keyframe_insert("location", frame=f0)
        o.location = home
        o.keyframe_insert("location", frame=f1)
    prefs.keyframe_new_interpolation_type = old


def shot_video_electronica():
    """One slow turn around the electronics."""
    show_only(is_dev)
    c = (40, 20, 9)
    az = -56
    world(center=(0.030, 0.032, 0.040), radius=0.8)
    studio_dark(c, az, dist=480)
    camera(orbit(c, 540, az, 30), c, lens=95, fstop=11, focus=c)
    turntable(c, FRAMES)


def shot_video_caja():
    """The lid (with interface and charger) comes down and closes, while the camera goes once around the case."""
    show_only(lambda o: True)
    c = (43.7, 22, -6)
    az = -58
    world(center=(0.030, 0.032, 0.040), radius=0.9)
    studio_dark((43.7, 22, 12), az, dist=720, scale=0.6)
    floor(-110.3)
    camera(orbit(c, 1080, az, 26), (43.7, 22, 4), lens=85, fstop=11, focus=c)
    slide(lid_side, (0, 0, 62), max(2, int(FRAMES * 0.10)), int(FRAMES * 0.42))
    turntable(c, FRAMES)


# ----------------------------------------------------------------------------- person
def skin_material():
    m = bpy.data.materials.new("piel")
    m.use_nodes = True
    nt = m.node_tree
    b = nt.nodes["Principled BSDF"]
    tc = nt.nodes.new("ShaderNodeTexCoord")
    big = nt.nodes.new("ShaderNodeTexNoise")
    big.inputs["Scale"].default_value = 18.0
    big.inputs["Detail"].default_value = 4.0
    nt.links.new(tc.outputs["Object"], big.inputs["Vector"])
    mixc = nt.nodes.new("ShaderNodeMix")
    mixc.data_type = "RGBA"
    mixc.inputs["A"].default_value = (0.40, 0.22, 0.15, 1)
    mixc.inputs["B"].default_value = (0.47, 0.27, 0.19, 1)
    nt.links.new(big.outputs["Fac"], mixc.inputs["Factor"])
    nt.links.new(mixc.outputs["Result"], b.inputs["Base Color"])
    b.inputs["Subsurface Weight"].default_value = 1.0
    b.inputs["Subsurface Radius"].default_value = (1.0, 0.36, 0.2)
    b.inputs["Subsurface Scale"].default_value = 0.0045
    b.inputs["Roughness"].default_value = 0.46
    b.inputs["Coat Weight"].default_value = 0.06
    b.inputs["Coat Roughness"].default_value = 0.3
    pores = nt.nodes.new("ShaderNodeTexVoronoi")
    pores.inputs["Scale"].default_value = 2600.0
    nt.links.new(tc.outputs["Object"], pores.inputs["Vector"])
    fine = nt.nodes.new("ShaderNodeTexNoise")
    fine.inputs["Scale"].default_value = 500.0
    fine.inputs["Detail"].default_value = 6.0
    nt.links.new(tc.outputs["Object"], fine.inputs["Vector"])
    add = nt.nodes.new("ShaderNodeMath")
    add.operation = "ADD"
    nt.links.new(pores.outputs["Distance"], add.inputs[0])
    nt.links.new(fine.outputs["Fac"], add.inputs[1])
    bp = nt.nodes.new("ShaderNodeBump")
    bp.inputs["Strength"].default_value = 0.09
    bp.inputs["Distance"].default_value = 0.0004
    nt.links.new(add.outputs[0], bp.inputs["Height"])
    nt.links.new(bp.outputs["Normal"], b.inputs["Normal"])
    return m


def arm_centre(v, z0):
    sl = v[(np.abs(v[:, 2] - z0) < 0.006) & (v[:, 0] > 0.02)]
    xs = np.sort(sl[:, 0])
    g = np.diff(xs)
    k = int(np.argmax(g))
    arm = sl[sl[:, 0] > xs[k] + g[k] / 2]
    return (arm.max(0) + arm.min(0)) / 2


CUFF_C = (44.0, 24.0, -60.0)      # centre of the cuff in the final layout (mm)


def mount_on_person(body_scale=0.9, front_tilt=34.0):
    """Append the CC0 base mesh, put the cuff 2 cm above the left elbow and parent the whole device to a root."""
    global ROOT
    with bpy.data.libraries.load(BODY, link=False) as (df, dt):
        dt.objects = ["GEO-body_male_realistic"]
    src = dt.objects[0]
    sc.collection.objects.link(src)
    src.location = (0, 0, 0)
    for m in src.modifiers:
        if m.type == "MULTIRES":
            m.levels = 3
            m.render_levels = 3
    bpy.context.view_layer.update()
    dg = bpy.context.evaluated_depsgraph_get()
    me = bpy.data.meshes.new_from_object(src.evaluated_get(dg))
    me.transform(Matrix.Scale(body_scale, 4))
    bpy.data.objects.remove(src)
    body = bpy.data.objects.new("persona", me)
    sc.collection.objects.link(body)
    for p in me.polygons:
        p.use_smooth = True
    me.materials.clear()
    me.materials.append(skin_material())

    n = len(me.vertices)
    co = np.empty(n * 3, np.float64)
    me.vertices.foreach_get("co", co)
    v = co.reshape(n, 3)
    c_hi = arm_centre(v, 1.165 * body_scale)
    c_lo = arm_centre(v, 1.07 * body_scale)
    a = Vector(c_lo - c_hi).normalized()                 # arm axis, towards the elbow
    ctr = Vector(c_hi) + a * ((1.165 - 1.122) * body_scale / abs(a.z))
    lat = Vector((1, 0, 0))
    z_d = (lat - a * lat.dot(a)).normalized()
    z_d = (Matrix.Rotation(math.radians(front_tilt), 3, a) @ z_d).normalized()   # turn the lid towards the front
    if z_d.y > 0:
        z_d = (Matrix.Rotation(math.radians(-2 * front_tilt), 3, a) @ z_d).normalized()
    y_d = z_d.cross(a).normalized()
    R = Matrix((a, y_d, z_d)).transposed()
    cuff_c = mm(CUFF_C)
    T = ctr - R @ cuff_c
    root = bpy.data.objects.new("HOLTER_ROOT", None)
    sc.collection.objects.link(root)
    root.matrix_world = Matrix.Translation(T) @ R.to_4x4()
    bpy.context.view_layer.update()
    for o in list(sc.objects):
        if o.type == "MESH" and "grupo" in o:
            mw = o.matrix_world.copy()
            o.parent = root
            o.matrix_parent_inverse = Matrix.Identity(4)
            o.matrix_basis = mw            # objects only carry translations: same local transform under the root
    ROOT = root
    bpy.context.view_layer.update()

    # the cuff squeezes the arm: pull the skin inside the cuff's inner ellipse (90 x 80 mm), fading out past its edges
    Rn = np.array(R)
    q = (v - np.array(T)) @ Rn * 1000.0                 # device mm
    u = q[:, 0] - CUFF_C[0]
    dy, dz = q[:, 1] - CUFF_C[1], q[:, 2] - CUFF_C[2]
    ia, ib = 44.2, 39.2
    s = np.sqrt((dy / ia) ** 2 + (dz / ib) ** 2)
    wgt = np.clip((78.0 - np.abs(u)) / 28.0, 0.0, 1.0)
    wgt = wgt * wgt * (3 - 2 * wgt)
    sel = (s > 1.0) & (s < 1.75) & (wgt > 0)
    k = 1.0 + wgt[sel] * (1.0 / s[sel] - 1.0)
    q2 = q.copy()
    q2[sel, 1] = CUFF_C[1] + dy[sel] * k
    q2[sel, 2] = CUFF_C[2] + dz[sel] * k
    v2 = (q2 / 1000.0) @ Rn.T + np.array(T)
    me.vertices.foreach_set("co", v2.reshape(-1))
    me.update()
    print("persona: eje brazo", tuple(round(x, 3) for x in a), "centro", tuple(round(x, 3) for x in ctr),
          "vertices comprimidos", int(sel.sum()), "max s", round(float(s[sel].max()), 2) if sel.any() else 0)
    return body


def shot_final_persona():
    show_only(lambda o: True)
    mount_on_person()
    c = W2((40, 18, 12))
    world(center=(0.030, 0.032, 0.040), edge=(0.002, 0.002, 0.003), ambient=(0.02, 0.022, 0.028), radius=0.9, cx=0.55, cy=0.5)
    front = Vector((0, -1, 0))
    left = Vector((1, 0, 0))          # the model's left side (it faces -Y)
    up = Vector((0, 0, 1))
    # key from the camera side and above, cool rim from behind-left, warm kicker from behind-right
    area("key", tuple(c + (front * 0.75 + left * 0.9 + up * 0.85).normalized() * 1.5), tuple(c), (0.8, 0.6), 17, (1.0, 0.96, 0.92), 100, world_space=True)
    area("rim_frio", tuple(c + (left * 0.5 - front * 1.0 + up * 0.5).normalized() * 1.5), tuple(c), (1.3, 0.25), 34, (0.70, 0.83, 1.0), 75, world_space=True)
    area("rim_cal", tuple(c + (-left * 1.0 - front * 0.6 + up * 0.55).normalized() * 1.7), tuple(c - left * 0.25 + up * 0.12), (1.0, 0.3), 26, (1.0, 0.80, 0.60), 80, world_space=True)
    area("relleno", tuple(c + (front * 1.0 - left * 0.3 - up * 0.1).normalized() * 1.8), tuple(c), (1.4, 1.2), 1.4, (0.80, 0.86, 1.0), 180, world_space=True)
    cam_pos = c + (front * 0.86 + left * 0.50 + up * 0.20).normalized() * 1.12
    camera(tuple(cam_pos), tuple(c - left * 0.085 + up * 0.012), lens=85, fstop=4.0, focus=tuple(W2((30, 40, 34))), world_space=True)


SHOTS = {k[5:]: v for k, v in list(globals().items()) if k.startswith("shot_")}
setup_engine()
SHOTS[SHOT]()
if SAVE:
    bpy.ops.wm.save_as_mainfile(filepath=SAVE, copy=True)
if FRAMES:
    import os
    sc.frame_start, sc.frame_end = 1, FRAMES
    sc.render.image_settings.color_depth = "8"
    sc.render.filepath = os.path.join(OUT, "f_")
    bpy.ops.render.render(animation=True)
else:
    bpy.ops.render.render(write_still=True)
print("RENDER OK", SHOT, OUT)
