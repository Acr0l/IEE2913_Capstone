"""Find, for each board mesh of the 3MF, the map from model coordinates to the KiCad board frame.

Matches the drill holes of the mesh against the drill centres of the KiCad plot (4 flips x voted translation).
Usage: python -I pcb_align.py <model.model> <texdir>
Writes <texdir>/align.json: {name: {a_axis, b_axis, sx, sy, tx, ty, front_faces_plus_n, matched, n_mesh}}
with  xk = sx*a + tx,  yk = sy*b + ty   (mm; a,b = model coords along a_axis,b_axis; n = a x b).
"""
import sys
import os
import json
from collections import Counter
import numpy as np
from shapely.geometry import Polygon
from shapely.ops import unary_union

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parts as P  # noqa: E402

parts = P.load(sys.argv[1])
texdir = sys.argv[2]


def mesh_holes(oid, n_axis, sign):
    p = parts[oid]
    v, f = p["v"], p["f"]
    n = np.cross(v[f[:, 1]] - v[f[:, 0]], v[f[:, 2]] - v[f[:, 0]])
    ln = np.linalg.norm(n, axis=1)
    ok = ln > 1e-9
    sel = f[ok][(n[ok] / ln[ok, None])[:, n_axis] * sign > 0.99]
    other = [k for k in range(3) if k != n_axis]
    u = unary_union([Polygon(v[t][:, other]).buffer(1e-4) for t in sel])
    res = []
    for gm in getattr(u, "geoms", [u]):
        for r in gm.interiors:
            q = Polygon(r)
            res.append((q.centroid.x, q.centroid.y))
    return np.array(res), other


BOARDS = {"principal": ("97", 2), "interfaz": ("53", 2), "bateria": ("15", 1)}
out = {}
for name, (oid, n_axis) in BOARDS.items():
    info = json.load(open(os.path.join(texdir, name + ".json")))
    kh = np.array([h[:2] for h in info["holes"]])
    mh, other = mesh_holes(oid, n_axis, 1)
    best = None
    for sx in (1, -1):
        for sy in (1, -1):
            votes = Counter()
            for a, b in mh:
                for xk, yk in kh:
                    votes[(round((xk - sx * a) * 5) / 5.0, round((yk - sy * b) * 5) / 5.0)] += 1
            (tx, ty), cnt = votes.most_common(1)[0]
            # refine translation with the matched pairs
            d = []
            for a, b in mh:
                e = kh - np.array([sx * a + tx, sy * b + ty])
                j = np.argmin((e ** 2).sum(1))
                if np.hypot(*e[j]) < 0.35:
                    d.append(e[j])
            if d:
                tx += float(np.mean(d, 0)[0])
                ty += float(np.mean(d, 0)[1])
            if best is None or len(d) > best["matched"]:
                best = dict(sx=sx, sy=sy, tx=round(tx, 3), ty=round(ty, 3), matched=len(d))
    axes = "xyz"
    a_ax, b_ax = other
    # handedness: n = a x b ; for (x,y)->+z ; for (x,z)-> -y
    n_dir = {(0, 1): "+z", (0, 2): "-y", (1, 2): "+x"}[(a_ax, b_ax)]
    # KiCad frame seen from the front has y down: det(sx,sy) = -1 means the front (F) side faces +n
    best.update(a_axis=axes[a_ax], b_axis=axes[b_ax], n_dir=n_dir, front_faces_plus_n=(best["sx"] * best["sy"] < 0),
                n_mesh=len(mh), n_kicad=len(kh), w_mm=info["w_mm"], h_mm=info["h_mm"])
    out[name] = best
    print(name, best)
json.dump(out, open(os.path.join(texdir, "align.json"), "w"), indent=1)
