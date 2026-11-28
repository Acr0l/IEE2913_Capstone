"""Cross-section study of the final layout (plane YZ, the arm axis is X) + interference between groups.

Usage: python -I seccion.py <ref.model> <layout.json> <out.png> [--choques]
Writes <out>.json with the occupied outline per group (0.1 mm raster) for the enclosure designer.
"""
import sys
import os
import json
import itertools
import numpy as np
import cv2
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parts as P  # noqa: E402
import layout as L  # noqa: E402

ref = P.load(sys.argv[1])
lay = L.Layout(sys.argv[2])
out = sys.argv[3]
RES = 10.0            # px per mm
Y0, Y1, Z0, Z1 = -60.0, 100.0, -120.0, 60.0
W, H = int((Y1 - Y0) * RES), int((Z1 - Z0) * RES)

world = {}
for rid, p in ref.items():
    g = P.group_of(rid, p)
    m = np.array(lay.body_matrix(rid, g))
    v = p["v"] @ m[:3, :3].T + m[:3, 3]
    world[rid] = dict(name=p["name"], group=g, v=v, f=p["f"], mn=v.min(0), mx=v.max(0))

masks = {}
xr = {}
for rid, b in world.items():
    g = b["group"]
    mk = masks.setdefault(g, np.zeros((H, W), np.uint8))
    px = np.stack([(b["v"][:, 1] - Y0) * RES, (Z1 - b["v"][:, 2]) * RES], 1)
    for t in b["f"]:
        cv2.fillConvexPoly(mk, np.round(px[t]).astype(np.int32), 1)
    a = xr.setdefault(g, [1e9, -1e9])
    a[0], a[1] = min(a[0], b["mn"][0]), max(a[1], b["mx"][0])

COL = {"principal": "#2e8b57", "interfaz": "#1f77b4", "bateria": "#8c564b", "cargador": "#9467bd", "bomba": "#7f7f7f",
       "manguera": "#bcbd22", "salida": "#17becf", "valvula": "#ff7f0e", "brazalete": "#333333"}
fig, ax = plt.subplots(figsize=(15, 13))
outl = {}
for g, mk in masks.items():
    cs, _ = cv2.findContours(mk, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    polys = []
    for c in cs:
        if len(c) < 3:
            continue
        c = cv2.approxPolyDP(c, 0.8, True)[:, 0, :].astype(float)
        yz = np.stack([c[:, 0] / RES + Y0, Z1 - c[:, 1] / RES], 1)
        polys.append(yz.round(2).tolist())
        ax.fill(yz[:, 0], yz[:, 1], color=COL.get(g, "k"), alpha=0.18 if g == "brazalete" else 0.55, lw=0.6, ec=COL.get(g, "k"))
    outl[g] = dict(polys=polys, x=[round(float(v), 2) for v in xr[g]])
    ys, zs = np.nonzero(mk.T)[0], np.nonzero(mk.T)[1]
    print(f"{g:10s} x[{xr[g][0]:7.2f},{xr[g][1]:7.2f}]  y[{ys.min() / RES + Y0:7.2f},{ys.max() / RES + Y0:7.2f}]  z[{Z1 - zs.max() / RES:7.2f},{Z1 - zs.min() / RES:7.2f}]")
json.dump(outl, open(out.replace(".png", ".json"), "w"))

cz = world[[r for r, b in world.items() if b["group"] == "brazalete"][0]]
cy, cc = (cz["mn"][1] + cz["mx"][1]) / 2, (cz["mn"][2] + cz["mx"][2]) / 2
print("brazalete centro (y,z)=(%.2f, %.2f) semiejes %.1f x %.1f" % (cy, cc, (cz["mx"][1] - cz["mn"][1]) / 2, (cz["mx"][2] - cz["mn"][2]) / 2))
# farthest point of every group from the cuff centre (radial envelope)
dev = np.zeros((H, W), np.uint8)
for g, mk in masks.items():
    if g != "brazalete":
        dev |= mk
zz, yy = np.nonzero(dev)
yw, zw = yy / RES + Y0, Z1 - zz / RES
r = np.hypot(yw - cy, zw - cc)
th = np.degrees(np.arctan2(yw - cy, zw - cc))
print("envolvente radial desde el centro del brazalete: r max %.1f ; angulo %.1f .. %.1f grados" % (r.max(), th.min(), th.max()))
for a0 in range(-50, 60, 10):
    s = (th >= a0) & (th < a0 + 10)
    if s.any():
        print("   %4d..%4d deg: r %.1f .. %.1f" % (a0, a0 + 10, r[s].min(), r[s].max()))
t = np.linspace(0, 2 * np.pi, 400)
for rr in (96.5, 99.0):
    ax.plot(cy + rr * np.cos(t), cc + rr * np.sin(t), "r--" if rr < 97 else "r-", lw=0.8)
ax.set_xlim(Y0 + 5, Y1 - 5); ax.set_ylim(-75, 55)
ax.set_xticks(range(-50, 96, 10)); ax.set_yticks(range(-70, 56, 10))
ax.set_xticks(range(-55, 96, 2), minor=True); ax.set_yticks(range(-74, 56, 2), minor=True)
ax.grid(True, which="major", alpha=0.5); ax.grid(True, which="minor", alpha=0.15)
ax.set_aspect("equal"); ax.set_xlabel("y (mm)"); ax.set_ylabel("z (mm)")
fig.tight_layout(); fig.savefig(out, dpi=75)

if "--choques" in sys.argv:
    import trimesh
    import manifold3d as m3

    def man(v, f):
        mm = m3.Manifold(m3.Mesh(vert_properties=np.asarray(v, dtype=np.float32), tri_verts=np.asarray(f, dtype=np.uint32)))
        if mm.status() != m3.Error.NoError or mm.volume() <= 0:
            tm = trimesh.Trimesh(v, f, process=True)
            mm = m3.Manifold(m3.Mesh(vert_properties=np.asarray(tm.vertices, dtype=np.float32), tri_verts=np.asarray(tm.faces, dtype=np.uint32)))
        return mm
    for b in world.values():
        b["m"] = man(b["v"], b["f"])
    DESIGN = {frozenset(("manguera", "bomba")), frozenset(("manguera", "valvula")), frozenset(("manguera", "principal"))}
    n = 0
    for a, b in itertools.combinations(world, 2):
        A, B = world[a], world[b]
        if A["group"] == B["group"] or np.any(A["mx"] < B["mn"]) or np.any(B["mx"] < A["mn"]):
            continue
        it = A["m"] ^ B["m"]
        if it.volume() > 0.05:
            tag = "calce manguera" if frozenset((A["group"], B["group"])) in DESIGN else "CHOQUE"
            n += tag == "CHOQUE"
            print(f"  {tag}: {A['group']}:{a}({A['name']}) x {B['group']}:{b}({B['name']})  {it.volume():.2f} mm3  caja {np.round(it.bounding_box(), 1)}")
    print("choques entre grupos:", n)
