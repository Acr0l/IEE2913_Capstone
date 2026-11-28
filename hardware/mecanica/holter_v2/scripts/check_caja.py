"""Interference check: every body of the device (final layout) against every printed part, and parts among themselves.

Usage: python -I check_caja.py <ref.model> <layout.json> <caja_dir>
Reports intersection volumes > 0.05 mm3.  "TOTAL choques: 0" = nothing collides.
"""
import sys
import os
import itertools
import numpy as np
import trimesh
import manifold3d as m3

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parts as P  # noqa: E402
import layout as L  # noqa: E402

ref = P.load(sys.argv[1])
lay = L.Layout(sys.argv[2])
caja = sys.argv[3]
TOL = 0.05


def man(v, f):
    mm = m3.Manifold(m3.Mesh(vert_properties=np.asarray(v, dtype=np.float32), tri_verts=np.asarray(f, dtype=np.uint32)))
    if mm.status() != m3.Error.NoError or mm.volume() <= 0:
        tm = trimesh.Trimesh(v, f, process=True)
        tm.merge_vertices()
        mm = m3.Manifold(m3.Mesh(vert_properties=np.asarray(tm.vertices, dtype=np.float32),
                                 tri_verts=np.asarray(tm.faces, dtype=np.uint32)))
    assert mm.status() == m3.Error.NoError, str(mm.status())
    return mm


dev = {}
for rid, p in ref.items():
    g = P.group_of(rid, p)
    m = np.array(lay.body_matrix(rid, g))
    v = p["v"] @ m[:3, :3].T + m[:3, 3]
    dev[rid] = dict(name=p["name"], group=g, m=man(v, p["f"]), mn=v.min(0), mx=v.max(0))
c = L.COUPLING
tube = m3.Manifold.cylinder(c["x1"] - c["x0"], c["r_out"], c["r_out"], 48) - m3.Manifold.cylinder(40, c["r_in"], c["r_in"], 48).translate([0, 0, -10])
tube = tube.rotate([0, 90, 0]).translate([c["x0"], c["axis_y"], c["axis_z"]])
tm = tube.to_mesh()
mh = np.array(lay.group_matrix("manguera"))
tv = np.asarray(tm.vert_properties)[:, :3] @ mh[:3, :3].T + mh[:3, 3]
dev["acople"] = dict(name="acople manguera", group="manguera", m=man(tv, np.asarray(tm.tri_verts)), mn=tv.min(0), mx=tv.max(0))

printed = {}
for nm in ("base", "tapa", "boton_izq", "boton_der", "overlay", "tornillos_base", "tornillos_tapa"):
    t = trimesh.load(os.path.join(caja, nm + ".stl"), process=True)
    t.merge_vertices()
    mm = man(t.vertices, t.faces)
    printed[nm] = dict(m=mm, mn=t.bounds[0], mx=t.bounds[1])
    print(f"{nm:15s} cerrado={t.is_watertight} vol={mm.volume() / 1000:.1f} cm3  {np.round(t.bounds[0], 1)} {np.round(t.bounds[1], 1)}")


def overlap(a, b):
    if np.any(a["mx"] < b["mn"]) or np.any(b["mx"] < a["mn"]):
        return 0.0, None
    it = a["m"] ^ b["m"]
    v = it.volume()
    return v, (np.round(it.bounding_box(), 1) if v > TOL else None)


n = 0
print("\n== dispositivo vs piezas impresas / tornilleria ==")
for rid, d in dev.items():
    for nm, pr in printed.items():
        v, box = overlap(d, pr)
        if v > TOL:
            n += 1
            print(f"  CHOQUE {d['group']}:{rid}({d['name']}) x {nm}: {v:.2f} mm3  caja {box}")
print("== piezas impresas entre si ==")
for a, b in itertools.combinations(printed, 2):
    v, box = overlap(printed[a], printed[b])
    if v > TOL:
        n += 1
        print(f"  CHOQUE {a} x {b}: {v:.2f} mm3  caja {box}")
print("== dispositivo entre grupos ==")
DESIGN = {frozenset(("manguera", "bomba")), frozenset(("manguera", "valvula")), frozenset(("manguera", "principal")),
          frozenset(("manguera", "salida"))}   # mangueras calzadas en sus boquillas
for a, b in itertools.combinations(list(dev), 2):
    ga, gb = dev[a]["group"], dev[b]["group"]
    if ga == gb:
        continue
    v, box = overlap(dev[a], dev[b])
    if v > TOL:
        tag = "calce de manguera (por diseno)" if frozenset((ga, gb)) in DESIGN else "CHOQUE"
        n += tag == "CHOQUE"
        print(f"  {tag} {ga}:{a}({dev[a]['name']}) x {gb}:{b}({dev[b]['name']}): {v:.2f} mm3  caja {box}")
print(f"\nTOTAL choques: {n}")
