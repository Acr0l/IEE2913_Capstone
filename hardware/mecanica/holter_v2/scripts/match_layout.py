"""Relate a re-arranged 3MF to the reference one: which body is which, and how each one moved.

Usage: python -I match_layout.py <ref.model> <new.model> <out.json>
Bodies keep their mesh (same vertex order) between Fusion exports, so every body of the new file is matched to
a reference body by topology and a rigid fit (Kabsch).  The result lets the rest of the pipeline keep working in
the reference frame (boards axis-aligned) and place every body with one 4x4 matrix.

out.json: {"bodies": {ref_id: {"new_id", "name", "group", "motion": index, "rms": mm}},
           "motions": [{"matrix": 4x4 row-major, "angle_deg", "axis", "bodies": n, "groups": [...]}],
           "changed": [...ref ids whose shape is not a rigid copy...]}
"""
import sys
import os
import json
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parts as P  # noqa: E402

ref = P.load(sys.argv[1])
new = P.load(sys.argv[2])


def kabsch(a, b):
    ca, cb = a.mean(0), b.mean(0)
    h = (a - ca).T @ (b - cb)
    u, s, vt = np.linalg.svd(h)
    d = np.sign(np.linalg.det(vt.T @ u.T))
    r = vt.T @ np.diag([1, 1, d]) @ u.T
    t = cb - r @ ca
    rms = float(np.sqrt((((a @ r.T) + t - b) ** 2).sum(1).mean()))
    return r, t, rms


def topo(p):
    return (p["name"], len(p["v"]), len(p["f"]))


by_topo = {}
for nid, p in new.items():
    by_topo.setdefault(topo(p), []).append(nid)

# 1) bodies whose topology is unique give the candidate rigid motions
motions = []


def motion_index(r, t):
    for i, (r0, t0) in enumerate(motions):
        if np.abs(r - r0).max() < 2e-4 and np.abs(t - t0).max() < 2e-2:
            return i
    motions.append((r, t))
    return len(motions) - 1


assign = {}
changed = []
for rid, p in ref.items():
    c = by_topo.get(topo(p), [])
    if len(c) == 1 and np.array_equal(p["f"], new[c[0]]["f"]):
        r, t, rms = kabsch(p["v"], new[c[0]]["v"])
        if rms < 0.02:
            assign[rid] = (c[0], motion_index(r, t), rms)
        else:
            changed.append(rid)
            assign[rid] = (c[0], None, rms)

# 2) repeated bodies: try every known motion and look for the new twin sitting exactly there
used = {v[0] for v in assign.values()}
for rid, p in ref.items():
    if rid in assign:
        continue
    best = None
    for nid in by_topo.get(topo(p), []):
        if nid in used:
            continue
        for i, (r, t) in enumerate(motions):
            e = float(np.sqrt((((p["v"] @ r.T) + t - new[nid]["v"]) ** 2).sum(1).mean()))
            if best is None or e < best[2]:
                best = (nid, i, e)
    if best and best[2] < 0.02:
        assign[rid] = best
        used.add(best[0])
    else:
        # last resort: its own rigid fit
        cands = [n for n in by_topo.get(topo(p), []) if n not in used]
        fit = None
        for nid in cands:
            r, t, rms = kabsch(p["v"], new[nid]["v"])
            if fit is None or rms < fit[3]:
                fit = (nid, r, t, rms)
        if fit and fit[3] < 0.02:
            assign[rid] = (fit[0], motion_index(fit[1], fit[2]), fit[3])
            used.add(fit[0])
        else:
            changed.append(rid)
            assign[rid] = (fit[0] if fit else None, None, fit[3] if fit else -1)

out = {"bodies": {}, "motions": [], "changed": changed}
members = {}
for rid, (nid, mi, rms) in assign.items():
    g = P.group_of(rid, ref[rid])
    out["bodies"][rid] = dict(new_id=nid, name=ref[rid]["name"], group=g, motion=mi, rms=round(rms, 4))
    if mi is not None:
        members.setdefault(mi, []).append((rid, g))
for i, (r, t) in enumerate(motions):
    ang = math_ang = float(np.degrees(np.arccos(np.clip((np.trace(r) - 1) / 2, -1, 1))))
    ax = np.array([r[2, 1] - r[1, 2], r[0, 2] - r[2, 0], r[1, 0] - r[0, 1]])
    ax = ax / np.linalg.norm(ax) if np.linalg.norm(ax) > 1e-9 else np.zeros(3)
    m = np.eye(4)
    m[:3, :3] = r
    m[:3, 3] = t
    groups = sorted({g for _, g in members.get(i, [])})
    out["motions"].append(dict(matrix=m.round(6).tolist(), angle_deg=round(ang, 3), axis=ax.round(4).tolist(),
                               bodies=len(members.get(i, [])), groups=groups))
    print(f"movimiento {i}: {len(members.get(i, [])):3d} cuerpos  giro {ang:7.3f} deg eje {ax.round(3)}  t {t.round(2)}  grupos {groups}")
print("sin calce rigido:", [(r, ref[r]["name"], assign[r][0], round(assign[r][2], 3)) for r in changed])
print("cuerpos nuevos sin usar:", [n for n in new if n not in {v[0] for v in assign.values()}])
# groups that do not move as one piece
for g in sorted({b["group"] for b in out["bodies"].values()}):
    ms = sorted({b["motion"] for b in out["bodies"].values() if b["group"] == g and b["motion"] is not None})
    if len(ms) != 1:
        print(f"  grupo {g}: movimientos {ms}")
        for b_id, b in out["bodies"].items():
            if b["group"] == g and b["motion"] != max(ms, key=lambda k: sum(1 for x in out['bodies'].values() if x['group'] == g and x['motion'] == k)):
                print(f"      {b_id} {b['name']} -> movimiento {b['motion']}")
json.dump(out, open(sys.argv[3], "w"), indent=1)
