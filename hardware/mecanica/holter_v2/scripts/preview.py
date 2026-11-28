"""Blender: quick diagnostic previews of a .blend.

Usage: blender -b <file.blend> --python preview.py -- <outdir> <spec.json>
spec.json: {"hide": ["substr", ...], "only": ["substr", ...], "res": [w,h], "samples": n,
            "views": [{"name":..., "az":deg, "el":deg, "ortho":bool, "target":[x,y,z] mm (opt), "dist": mm (opt), "scale": mm (opt)}]}
"""
import sys
import json
import math
import bpy
from mathutils import Vector

argv = sys.argv[sys.argv.index("--") + 1:]
outdir, spec = argv[0], json.load(open(argv[1]))
sc = bpy.context.scene


def gpu():
    sc.render.engine = "CYCLES"
    try:
        p = bpy.context.preferences.addons["cycles"].preferences
        p.compute_device_type = "OPTIX"
        p.get_devices()
        for d in p.devices:
            d.use = d.type == "OPTIX"
        sc.cycles.device = "GPU"
    except Exception as e:  # CPU fallback
        print("GPU setup failed:", e)


gpu()
sc.cycles.samples = spec.get("samples", 48)
sc.cycles.use_denoising = True
sc.render.resolution_x, sc.render.resolution_y = spec.get("res", [1400, 1000])
sc.render.film_transparent = False
sc.view_settings.view_transform = "Standard"

hide = spec.get("hide", [])
only = spec.get("only", [])
objs = []
for ob in sc.objects:
    if ob.type != "MESH":
        continue
    h = bool(any(s in ob.name for s in hide) or (only and not any(s in ob.name for s in only)))
    ob.hide_render = h
    if not h:
        objs.append(ob)

mn = Vector((1e9,) * 3)
mx = Vector((-1e9,) * 3)
for ob in objs:
    for c in ob.bound_box:
        w = ob.matrix_world @ Vector(c)
        mn = Vector(map(min, mn, w))
        mx = Vector(map(max, mx, w))
center = (mn + mx) / 2
radius = (mx - mn).length / 2
print("bbox mm", [round(v * 1000, 2) for v in mn], [round(v * 1000, 2) for v in mx])

world = bpy.data.worlds.new("w")
sc.world = world
world.use_nodes = True
world.node_tree.nodes["Background"].inputs[0].default_value = (0.9, 0.9, 0.92, 1)
world.node_tree.nodes["Background"].inputs[1].default_value = 0.9

sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
sun.data.energy = 2.5
sun.data.angle = math.radians(20)
sun.rotation_euler = (math.radians(40), 0, math.radians(30))
sc.collection.objects.link(sun)

cam = bpy.data.objects.new("cam", bpy.data.cameras.new("cam"))
sc.collection.objects.link(cam)
sc.camera = cam
cam.data.clip_start = 0.001
cam.data.clip_end = 100

for v in spec["views"]:
    tgt = Vector(v["target"]) * 0.001 if "target" in v else center
    az, el = math.radians(v["az"]), math.radians(v["el"])
    d = Vector((math.cos(el) * math.cos(az), math.cos(el) * math.sin(az), math.sin(el)))
    if v.get("ortho", True):
        cam.data.type = "ORTHO"
        cam.data.ortho_scale = v.get("scale", radius * 2000 * 1.05) * 0.001 if "scale" in v else radius * 2.1
        cam.location = tgt + d * (radius * 4 + 0.5)
    else:
        cam.data.type = "PERSP"
        cam.data.lens = 60
        cam.location = tgt + d * (v.get("dist", radius * 1000 * 4.5) * 0.001)
    cam.rotation_euler = (-d).to_track_quat("-Z", "Y").to_euler()
    sc.render.filepath = f"{outdir}/{v['name']}.png"
    bpy.ops.render.render(write_still=True)
    print("rendered", v["name"])
