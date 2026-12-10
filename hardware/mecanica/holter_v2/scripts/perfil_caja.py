"""Design the cross-section (plane YZ) of the curved enclosure from what is really inside.

Usage: python -I perfil_caja.py <ref.model> <layout.json> <out_dir>

The skin is a chain of tangent curves (mm, arm axis = X):
  chin line -> pump lobe (circle around the pump axis) -> back (circle concentric with the cuff, tangent to the lobe)
  -> fillet -> flat deck over the interface board -> shoulder arc -> flank arc down to the cuff
The lobe / back / deck follow directly from the parts; the shoulder and flank are searched for the smallest section
that still leaves CLEAR + WALL around every part.  The saddle is cut later with the exact cuff ellipse (FreeCAD).
Writes perfil.json (dense outline, counter-clockwise from the top) and perfil.png.
"""
import sys
import os
import json
import math
import itertools
import numpy as np
import cv2
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from shapely.geometry import Polygon, Point
from shapely.ops import unary_union
from shapely import affinity, prepared

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import parts as P  # noqa: E402
import layout as L  # noqa: E402

ref = P.load(sys.argv[1])
lay = L.Layout(sys.argv[2])
outdir = sys.argv[3]

CLEAR = 1.0          # air around the parts
WALL = 2.5
R_MIN = 13.0         # smallest convex radius anywhere on the skin
R_FILLET = 50.0      # blend between the curved back and the flat deck
GAP_ADH = 0.3
FLOOR = 2.4
IF_CEIL = 48.4       # flat ceiling over the interface board (its own frame)
DECK_Y = (8.0, 38.6)  # extent of the board the deck must cover flat (interface frame)
TIP_L = -46.5        # left tip of the saddle: y offset from the cuff centre
QS = 64

RES = 10.0
Y0, Y1, Z0, Z1 = -70.0, 110.0, -125.0, 65.0
Wp, Hp = int((Y1 - Y0) * RES), int((Z1 - Z0) * RES)


def to_poly(mask):
    cs, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_NONE)
    polys = []
    for c in cs:
        if len(c) < 4:
            continue
        c = c[:, 0, :].astype(float)
        q = Polygon(np.stack([c[:, 0] / RES + Y0, Z1 - c[:, 1] / RES], 1)).buffer(0)
        if q.area > 0.05:
            polys.append(q)
    return unary_union(polys)


mask = np.zeros((Hp, Wp), np.uint8)
m_if = np.array(lay.group_matrix("interfaz"))
m_main = np.array(lay.group_matrix("principal"))
xs = [1e9, -1e9]
cuff = None
for rid, p in ref.items():
    g = P.group_of(rid, p)
    m = np.array(lay.body_matrix(rid, g))
    v = p["v"]
    if g == "brazalete":
        w = v @ m[:3, :3].T + m[:3, 3]
        cuff = ((w[:, 1].min() + w[:, 1].max()) / 2, (w[:, 2].min() + w[:, 2].max()) / 2,
                (w[:, 1].max() - w[:, 1].min()) / 2, (w[:, 2].max() - w[:, 2].min()) / 2)
        continue
    if g == "interfaz":
        v = v.copy()
        v[:, 2] = np.minimum(v[:, 2], IF_CEIL - CLEAR)     # LED domes and button stems go through the lid
    w = v @ m[:3, :3].T + m[:3, 3]
    if g != "salida":        # the air port sticks out through the end wall: it does not set the length of the case
        xs = [min(xs[0], w[:, 0].min()), max(xs[1], w[:, 0].max())]
    px = np.stack([(w[:, 1] - Y0) * RES, (Z1 - w[:, 2]) * RES], 1)
    for t in p["f"]:
        cv2.fillConvexPoly(mask, np.round(px[t]).astype(np.int32), 1)
dev = to_poly(mask).simplify(0.03)
CY, CZ, CA, CB = cuff
C0 = np.array([CY, CZ])


def ellipse(extra):
    return affinity.scale(Point(CY, CZ).buffer(1.0, quad_segs=180), CA + extra, CB + extra)


def frame_pt(m, y, z):
    q = m @ np.array([0.0, y, z, 1.0])
    return np.array([q[1], q[2]])


deck_slab = Polygon([frame_pt(m_if, DECK_Y[0], IF_CEIL - 6), frame_pt(m_if, DECK_Y[1], IF_CEIL - 6),
                     frame_pt(m_if, DECK_Y[1], IF_CEIL - CLEAR), frame_pt(m_if, DECK_Y[0], IF_CEIL - CLEAR)])
need = unary_union([dev, deck_slab]).buffer(CLEAR, quad_segs=QS)     # the cavity must contain this
target = need.buffer(WALL - 0.05, quad_segs=QS)                       # the skin must contain this
target_p = prepared.prep(target)

# ---- fixed primitives -------------------------------------------------------------------------------------------
pump = frame_pt(m_main, -2.0, 18.0)                 # pump / air-port axis
r_lobe = 16.0 + CLEAR + WALL + 0.3                   # the air-port disc (R16) is the widest thing on that axis
R_back = float(np.linalg.norm(pump - C0) + r_lobe)   # back circle: concentric with the cuff, tangent to the lobe
n = (m_if[:3, :3] @ np.array([0, 0, 1.0]))[1:]       # deck normal (unit, world y/z)
t = np.array([n[1], -n[0]])                          # along the deck, towards +y
d_deck = float(n @ (frame_pt(m_if, 20.0, IF_CEIL + WALL + 0.15) - C0))       # distance of the outer deck plane from C0
assert R_back > d_deck, "the deck would stick out of the back circle"


def arc(c, r, a0, a1, step=0.4):
    """Points on a circle from angle a0 to a1 (radians, either direction)."""
    k = max(2, int(abs(a1 - a0) * r / step))
    a = np.linspace(a0, a1, k)
    return np.stack([c[0] + r * np.cos(a), c[1] + r * np.sin(a)], 1)


def ang(v):
    return math.atan2(v[1], v[0])


def cw_to(a_from, a_to):
    """Clockwise sweep target (a_to <= a_from)."""
    while a_to > a_from:
        a_to -= 2 * math.pi
    return a_to


# left tip on the cuff and the chin line tangent to the lobe
e_a, e_b = CA + GAP_ADH, CB + GAP_ADH
tipL = np.array([CY + TIP_L, CZ + e_b * math.sqrt(1 - (TIP_L / e_a) ** 2)])
dv = tipL - pump
dist = np.linalg.norm(dv)
al = math.acos(r_lobe / dist)
q1 = pump + r_lobe * np.array([math.cos(ang(dv) - al), math.sin(ang(dv) - al)])      # tangent point (left side)
chin_dir = (tipL - q1) / np.linalg.norm(tipL - q1)
chin_start = tipL + chin_dir * 30.0                                                   # well inside the cuff
q2_ang = ang(pump - C0)                                                               # lobe / back tangency
# fillet between back circle and deck line
cf_n = d_deck - R_FILLET
cf_t = -math.sqrt((R_back - R_FILLET) ** 2 - cf_n ** 2)
cfil = C0 + cf_n * n + cf_t * t
f_on_back = C0 + R_back * (cfil - C0) / np.linalg.norm(cfil - C0)
f_on_deck = C0 + d_deck * n + cf_t * t
foot_local_y = float((np.linalg.inv(m_if) @ np.array([0, *(C0 + d_deck * n), 1.0]))[1])


def outline(y_l, ra, phi, rb):
    """Full closed polygon for a shoulder (ra, sweep phi deg) and flank (rb) starting at deck station y_l."""
    t1 = C0 + d_deck * n + (y_l - foot_local_y) * t
    ca = t1 - ra * n
    a_n = ang(n)
    a2 = a_n - math.radians(phi)
    n2 = np.array([math.cos(a2), math.sin(a2)])
    t2 = ca + ra * n2
    cb = t2 - rb * n2
    pts = [chin_start[None, :], q1[None, :]]
    pts.append(arc(pump, r_lobe, ang(q1 - pump), cw_to(ang(q1 - pump), q2_ang)))
    pts.append(arc(C0, R_back, q2_ang, cw_to(q2_ang, ang(f_on_back - C0))))
    pts.append(arc(cfil, R_FILLET, ang(f_on_back - cfil), cw_to(ang(f_on_back - cfil), ang(f_on_deck - cfil))))
    pts.append(t1[None, :])
    pts.append(arc(ca, ra, a_n, a2))
    pts.append(arc(cb, rb, a2, a2 - math.radians(150)))
    p = np.concatenate(pts)
    # stop the flank once it is 25 mm inside the cuff, then close through the cuff centre
    inside = ((p[:, 0] - CY) / (CA - 25)) ** 2 + ((p[:, 1] - CZ) / (CB - 25)) ** 2 < 1
    first = len(p) // 2 + int(np.argmax(inside[len(p) // 2:])) if inside[len(p) // 2:].any() else len(p)
    p = np.concatenate([p[:first], C0[None, :]])
    return Polygon(p).buffer(0)


best = None
worst = None
for y_l, ra, phi, rb in itertools.product((36.0, 37.0, 38.0, 39.0), (12, 14, 16, 18, 21, 24), (35, 42, 50, 58, 66, 74),
                                           (26, 30, 34, 38, 44, 50, 58, 68)):
    if ra < R_MIN or rb < R_MIN:
        continue
    poly = outline(y_l, ra, phi, rb)
    if poly.geom_type != "Polygon":
        continue
    if not poly.contains(target):
        d = target.difference(poly)
        if worst is None or d.area < worst[0]:
            worst = (d.area, (y_l, ra, phi, rb), d.bounds)
        continue
    body = poly.difference(ellipse(GAP_ADH))
    # prefer a long flat deck first, then the smallest section
    score = body.area - 60.0 * y_l
    if best is None or score < best[0]:
        best = (score, (y_l, ra, phi, rb), poly)
assert best, "ningun perfil contiene el contenido; el mejor deja fuera %.2f mm2 %s en %s" % (worst[0], worst[1], [round(v, 1) for v in worst[2]])
(y_l, ra, phi, rb), outer = best[1], best[2]
cav = outer.buffer(-WALL, quad_segs=QS).difference(ellipse(GAP_ADH + FLOOR))
body = outer.difference(ellipse(GAP_ADH))
miss = need.difference(outer.buffer(-WALL, quad_segs=QS)).area
print("brazalete: centro (%.2f, %.2f) semiejes %.1f x %.1f ; contenido en x [%.2f, %.2f]" % (CY, CZ, CA, CB, xs[0], xs[1]))
print("lobulo: eje (%.2f, %.2f) r %.2f | lomo: R %.2f | cubierta a %.2f del centro, plana desde y_local %.1f hasta %.1f"
      % (pump[0], pump[1], r_lobe, R_back, d_deck, foot_local_y + cf_t, y_l))
print("hombro r %.0f barrido %.0f grados | flanco r %.0f" % (ra, phi, rb))
print("contenido fuera de la cavidad: %.3f mm2 (debe ser 0)" % miss)
b = body.bounds
print("seccion: y [%.1f, %.1f] (%.1f mm)  z [%.1f, %.1f] ; altura sobre la cumbre del brazalete %.1f mm ; area %.0f mm2"
      % (b[0], b[2], b[2] - b[0], b[1], b[3], b[3] - (CZ + CB), body.area))

# ---- exact geometry for CAD: the same chain of lines and arcs, offset inwards by d (same centres, radius - d) --------
t1 = C0 + d_deck * n + (y_l - foot_local_y) * t
ca = t1 - ra * n
a_n = ang(n)
a2 = a_n - math.radians(phi)
n2 = np.array([math.cos(a2), math.sin(a2)])
cb = (ca + ra * n2) - rb * n2
u_chin = (pump - q1) / r_lobe                       # inward normal of the chin line
# flank end: first point 25 mm inside the cuff
a3 = a2
while True:
    a3 -= math.radians(0.5)
    p = cb + rb * np.array([math.cos(a3), math.sin(a3)])
    if ((p[0] - CY) / (CA - 25)) ** 2 + ((p[1] - CZ) / (CB - 25)) ** 2 < 1:
        break


def on(c, r, a):
    return [float(c[0] + r * math.cos(a)), float(c[1] + r * math.sin(a))]


def arc_seg(c, r, a_from, a_to):
    a_to = cw_to(a_from, a_to)
    return dict(kind="arc", p0=on(c, r, a_from), pm=on(c, r, (a_from + a_to) / 2), p1=on(c, r, a_to),
                c=[float(c[0]), float(c[1])], r=float(r))


def line_seg(p0, p1):
    return dict(kind="line", p0=[float(p0[0]), float(p0[1])], p1=[float(p1[0]), float(p1[1])])


def chain(d):
    a_q1 = ang(q1 - pump)
    segs = [line_seg(chin_start + d * u_chin, on(pump, r_lobe - d, a_q1)),
            arc_seg(pump, r_lobe - d, a_q1, q2_ang),
            arc_seg(C0, R_back - d, q2_ang, ang(f_on_back - C0)),
            arc_seg(cfil, R_FILLET - d, ang(f_on_back - cfil), a_n),
            line_seg(on(cfil, R_FILLET - d, a_n), on(ca, ra - d, a_n)),
            arc_seg(ca, ra - d, a_n, a2),
            arc_seg(cb, rb - d, a2, a3)]
    segs.append(line_seg(segs[-1]["p1"], C0))
    segs.append(line_seg(C0, segs[0]["p0"]))
    for i in range(len(segs)):               # snap: every segment starts exactly where the previous one ends
        segs[i]["p0"] = list(segs[i - 1]["p1"])
    return segs


chains = {"%.2f" % d: chain(d) for d in (0.0, WALL, WALL + 0.2, WALL + 1.7)}
# sanity: the chain must describe the polygon that was verified above
def chain_poly(segs):
    out = []
    for s in segs:
        if s["kind"] == "line":
            out.append(s["p0"])
        else:
            c = np.array(s["c"])
            a_0 = ang(np.array(s["p0"]) - c)
            out += arc(c, s["r"], a_0, cw_to(a_0, ang(np.array(s["p1"]) - c)), 0.3).tolist()
    return Polygon(out).buffer(0)


dif = body.symmetric_difference(chain_poly(chains["0.00"]).difference(ellipse(GAP_ADH))).area     # visible part only
assert dif < 0.5, "cadena y poligono no coinciden (%.2f mm2)" % dif
assert need.difference(chain_poly(chains["%.2f" % WALL])).area < 0.05, "la cadena de la cavidad no contiene el contenido"
# ---- print feet: both saddle tips are knife edges, and one sits 4 mm higher than the other.  One plane truncates
# both, leaving a flat strip LAND mm wide under each tip; the part is printed lying on that plane. ----------------
LAND = 6.0
from shapely.geometry import LineString  # noqa: E402

body_exact = chain_poly(chains["0.00"]).difference(ellipse(GAP_ADH))
tips = [p for p in body_exact.exterior.coords if p[1] < CZ + CB - 12]
tip_l = min((p for p in tips if p[0] < CY), key=lambda p: p[1])
tip_r = min((p for p in tips if p[0] > CY), key=lambda p: p[1])


def lands(h_l, h_r):
    a, b = np.array([tip_l[0], tip_l[1] + h_l]), np.array([tip_r[0], tip_r[1] + h_r])
    u = (b - a) / np.linalg.norm(b - a)
    cut = LineString([a - 80 * u, b + 80 * u]).intersection(body_exact)
    segs = list(getattr(cut, "geoms", [cut]))
    w_l = sum(s.length for s in segs if s.centroid.x < CY)
    w_r = sum(s.length for s in segs if s.centroid.x > CY)
    return w_l, w_r, a, b


def solve(side, other_h):
    lo, hi = 0.2, 14.0
    for _ in range(40):
        mid = (lo + hi) / 2
        w = lands(mid, other_h)[0] if side == 0 else lands(other_h, mid)[1]
        lo, hi = (mid, hi) if w < LAND else (lo, mid)
    return (lo + hi) / 2


h_l = h_r = 4.0
for _ in range(8):
    h_l = solve(0, h_r)
    h_r = solve(1, h_l)
w_l, w_r, pa, pb = lands(h_l, h_r)
tilt = math.degrees(math.atan2(pb[1] - pa[1], pb[0] - pa[0]))
print("apoyo de impresion: franjas de %.2f y %.2f mm ; corta %.2f y %.2f mm de cada filo ; plano inclinado %.2f grados"
      % (w_l, w_r, h_l, h_r, tilt))

json.dump(dict(chains=chains, wall=WALL, clear=CLEAR, floor=FLOOR, gap=GAP_ADH,
               cuff=dict(y=CY, z=CZ, a=CA, b=CB), x_content=[round(v, 3) for v in xs], if_ceil=IF_CEIL,
               pump=[float(pump[0]), float(pump[1])], r_lobe=r_lobe, r_back=R_back, deck_dist=d_deck,
               deck_flat=[foot_local_y + cf_t, y_l], shoulder=[ra, phi], flank=rb,
               apoyo=dict(a=[float(pa[0]), float(pa[1])], b=[float(pb[0]), float(pb[1])], tilt_deg=tilt,
                          land=[w_l, w_r], corte=[h_l, h_r])),
          open(os.path.join(outdir, "perfil.json"), "w"), indent=1)

fig, ax = plt.subplots(figsize=(15, 12))


def draw(g, **kw):
    for q in getattr(g, "geoms", [g]):
        if q.geom_type == "Polygon" and not q.is_empty:
            ax.fill(*q.exterior.xy, **kw)


draw(ellipse(0), color="#999999", alpha=0.35)
draw(body, color="#e9e6dc", ec="k", lw=1.2)
draw(cav, color="white", ec="#888888", lw=0.8)
draw(dev, color="#2e8b57", alpha=0.75)
ax.axhline(7.0, color="#cc3333", lw=0.8, ls="--")
ax.set_xlim(-55, 95); ax.set_ylim(-70, 50)
ax.set_xticks(range(-50, 96, 10)); ax.set_yticks(range(-70, 51, 10))
ax.grid(True, alpha=0.4); ax.set_aspect("equal"); ax.set_xlabel("y (mm)"); ax.set_ylabel("z (mm)")
ax.set_title("Seccion de la caja (eje del brazo = X, perpendicular al dibujo)")
fig.tight_layout(); fig.savefig(os.path.join(outdir, "perfil.png"), dpi=75)
