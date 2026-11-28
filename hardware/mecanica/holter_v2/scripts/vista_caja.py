"""Blender: quick neutral look at the printed parts (and optionally the device) to judge the shape.

Usage: blender -b --factory-startup --python vista_caja.py -- <caja_dir> <out_dir> [<scene.blend>]
"""
import sys
import os
import math
import bpy
from mathutils import Vector

argv = sys.argv[sys.argv.index("--") + 1:]
caja, outdir = argv[0], argv[1]
bpy.ops.wm.read_factory_settings(use_empty=True)
sc = bpy.context.scene
S = 0.001


def mat(name, col, rough=0.45):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    b = m.node_tree.nodes["Principled BSDF"]
    b.inputs["Base Color"].default_value = (*col, 1)
    b.inputs["Roughness"].default_value = rough
    return m


M = {"base": mat("b", (0.75, 0.75, 0.73)), "tapa": mat("t", (0.80, 0.80, 0.78)), "boton_izq": mat("bt", (0.1, 0.1, 0.11)),
     "boton_der": mat("bt2", (0.1, 0.1, 0.11)), "overlay": mat("ov", (0.02, 0.02, 0.025), 0.1),
     "tornillos_base": mat("s", (0.05, 0.05, 0.05)), "tornillos_tapa": mat("s2", (0.05, 0.05, 0.05))}
objs = {}
for nm in M:
    bpy.ops.wm.stl_import(filepath=os.path.join(caja, nm + ".stl"), global_scale=S)
    ob = bpy.context.selected_objects[0]
    ob.name = nm
    ob.data.materials.append(M[nm])
    for p in ob.data.polygons:
        p.use_smooth = True
    ob.data.set_sharp_from_angle(angle=math.radians(28))
    objs[nm] = ob

sc.render.engine = "CYCLES"
try:
    p = bpy.context.preferences.addons["cycles"].preferences
    p.compute_device_type = "OPTIX"
    p.get_devices()
    for d in p.devices:
        d.use = d.type == "OPTIX"
    sc.cycles.device = "GPU"
except Exception as e:
    print(e)
sc.cycles.samples = 48
sc.render.resolution_x, sc.render.resolution_y = 1300, 900
sc.view_settings.view_transform = "Standard"
w = bpy.data.worlds.new("w")
sc.world = w
w.use_nodes = True
w.node_tree.nodes["Background"].inputs[0].default_value = (0.75, 0.76, 0.78, 1)
sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
sun.data.energy = 3.0
sun.data.angle = math.radians(25)
sun.rotation_euler = (math.radians(42), 0, math.radians(25))
sc.collection.objects.link(sun)
cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
sc.collection.objects.link(cam)
sc.camera = cam
cam.data.type = "ORTHO"
cam.data.clip_start, cam.data.clip_end = 0.001, 10


def shot(name, az, el, tgt, scale, hide=()):
    for k, ob in objs.items():
        ob.hide_render = k in hide
    a, e = math.radians(az), math.radians(el)
    d = Vector((math.cos(e) * math.cos(a), math.cos(e) * math.sin(a), math.sin(e)))
    cam.data.ortho_scale = scale * S
    cam.location = Vector(tgt) * S + d * 1.0
    cam.rotation_euler = (-d).to_track_quat("-Z", "Y").to_euler()
    sc.render.filepath = os.path.join(outdir, name + ".png")
    bpy.ops.render.render(write_still=True)


C = (38.5, 21, 3)
LIDP = ("tapa", "overlay", "boton_izq", "boton_der", "tornillos_tapa")
shot("cv_iso", -58, 30, C, 190)
shot("cv_end", 0, 4, C, 190)
shot("cv_isoB", 122, 28, C, 190)
shot("cv_base", -62, 48, C, 190, hide=LIDP)
shot("cv_tapa_abajo", -70, -42, (38.5, 21, 20), 190, hide=("base", "tornillos_base"))
