# -*- coding: utf-8 -*-
"""Caja curva del Holter V2 (FreeCAD, parametrica).

Uso:  freecadcmd caja_curva.py     con variables de entorno
        CAJA_OUT      carpeta de salida (STEP + STL)
        CAJA_WORK     carpeta con perfil.json (perfil_caja.py) y layout.json (match_layout.py)
        CAJA_SCRIPTS  carpeta de estos scripts

La piel es la extrusion a lo largo del brazo (X) del perfil de perfil.json, con los extremos redondeados y la
silla cortada con la elipse exacta del brazalete.  Los soportes se definen en el marco propio de cada placa
(coordenadas del primer export de Fusion, placas alineadas a los ejes) y se llevan a su posicion final con la
matriz rigida de layout.json; por eso las cotas de componentes son las mismas de siempre.
"""
import os
import sys
import json
import math
import FreeCAD as App
import Part
import MeshPart
from FreeCAD import Vector as V

OUT = os.environ.get("CAJA_OUT", ".")
WORK = os.environ.get("CAJA_WORK", ".")
sys.path.insert(0, os.environ.get("CAJA_SCRIPTS", "."))
import layout as L  # noqa: E402

PF = json.load(open(os.path.join(WORK, "perfil.json")))
LAY = L.Layout(os.path.join(WORK, "layout.json"))

# ----------------------------------------------------------------------------- parametros
WALL = PF["wall"]
X0, X1 = PF["x_content"][0] - 0.8 - WALL, PF["x_content"][1] + 0.7 + WALL     # exterior a lo largo del brazo
R_END = 8.0                    # redondeo de los extremos (los botones quedan a 6,6 mm de cada extremo)
ZS = 7.0                       # plano de union base / tapa (altura del eje de la bomba: todo entra desde arriba)
CUFF = PF["cuff"]
GAP_ADH, FLOOR = PF["gap"], PF["floor"]
IF_CEIL = PF["if_ceil"] + 0.15  # cielo plano sobre la placa de interfaz (marco interfaz)
DECK = IF_CEIL + WALL           # cara exterior plana de la tapa (marco interfaz)

PUMP_Y, PUMP_Z, PUMP_R, DISC_R = -2.0, 18.0, 15.0, 16.0          # marco principal
PCB_T = 1.51
IF_Z0, IF_Z1 = 36.91, 38.42                                       # marco interfaz
BAT_Y0, BAT_Y1 = 57.24, 58.76                                     # marco baterias (cara inferior / superior)
BAT_ZB = -4.47
BAT2 = (67.985, 6.185, 9.145)                                     # eje de la celda de afuera (y, z, r) marco baterias
LEDS = [(50.5, 25.31), (60.5, 25.31)]
BTNS = [(5.6, 25.31), (80.6, 25.31)]
BTN_TOP = 42.8
BUZ = (71.5, 16.56)
OLED_WIN = (17.0, 39.0, 20.0, 31.1)
IF_HOLES = [(1.0, 12.56), (46.0, 12.56)]
CHG_HOLES = [(82.28, 31.81), (82.28, 45.81)]
CHG_TOP, CHG_BOT = 23.83, 22.83
CLAMPS = [(10.0, -2.8, "y")]                                         # tornillo M3 + golilla sobre el canto del PCB
EAR = (9.2, 14.6)              # oreja de la tapa en el extremo -X (rango y): recibe el tornillo y pisa el PCB
ISLAND = (1.3, 86.2, 11.5, 35.5, 5.0, 0.6)                          # rebaje de la interfaz (x0,x1,y0,y1,r,prof)
LID_SCREWS = [(11.9, 3.0)]                                          # (y, z) tornillo M3 horizontal, extremo -X
HOOKS = [(-22.0, -12.0), (46.0, 56.0)]                              # pestañas de la tapa en el extremo +X (rangos y)


def mat(m):
    """4x4 rigido exacto: la rotacion del json viene redondeada a 6 decimales y se re-ortonormaliza."""
    a, b = V(m[0][0], m[1][0], m[2][0]), V(m[0][1], m[1][1], m[2][1])
    a.normalize()
    b = b - a * b.dot(a)
    b.normalize()
    c = a.cross(b)
    return App.Matrix(a.x, b.x, c.x, m[0][3], a.y, b.y, c.y, m[1][3], a.z, b.z, c.z, m[2][3], 0, 0, 0, 1)


M_MAIN, M_BAT, M_IF = (mat(LAY.group_matrix(g)) for g in ("principal", "bateria", "interfaz"))


def tf(shape, m):
    s = shape.copy()
    s.transformShape(m)
    return s


def pt(m, x, y, z):
    return m.multVec(V(x, y, z))


# ----------------------------------------------------------------------------- utilidades
def box(x0, x1, y0, y1, z0, z1):
    return Part.makeBox(x1 - x0, y1 - y0, z1 - z0, V(x0, y0, z0))


def cylz(x, y, r, z0, z1):
    return Part.makeCylinder(r, z1 - z0, V(x, y, z0), V(0, 0, 1))


def cylx(y, z, r, x0, x1):
    return Part.makeCylinder(r, x1 - x0, V(x0, y, z), V(1, 0, 0))


def rrect(x0, x1, y0, y1, r, z0, z1):
    b = box(x0, x1, y0, y1, z0, z1)
    ed = [e for e in b.Edges if abs(e.Vertexes[0].Z - e.Vertexes[1].Z) > 1e-6]
    return b.makeFillet(r, ed)


def slot_x(yc, zc, w, h, x0, x1):
    r = h / 2.0
    s = box(x0, x1, yc - w / 2 + r, yc + w / 2 - r, zc - r, zc + r)
    return s.fuse(cylx(yc - w / 2 + r, zc, r, x0, x1)).fuse(cylx(yc + w / 2 - r, zc, r, x0, x1))


def ellipse_x(extra, x0, x1):
    yc, zc, a, b = CUFF["y"], CUFF["z"], CUFF["a"] + extra, CUFF["b"] + extra
    e = Part.Ellipse(V(x0, yc + a, zc), V(x0, yc, zc + b), V(x0, yc, zc))
    return Part.Face(Part.Wire(e.toShape())).extrude(V(x1 - x0, 0, 0))


def fuse(a, items):
    for i, s in enumerate(items):
        if s.isNull() or not s.isValid() or s.Volume < 1e-6 or s.Volume > 5e5:
            print("   AVISO: pieza %d vacia o invalida (vol %s), se omite" % (i, "nula" if s.isNull() else "%.1f" % s.Volume))
            continue
        try:
            r = a.fuse(s)
        except Exception as ex:      # noqa: BLE001
            print("   AVISO: la union %d lanzo excepcion (%s), se omite" % (i, str(ex)[:80]))
            continue
        if r.isNull() or (not r.isValid()) or r.Volume < a.Volume * 0.998 or r.Volume > a.Volume + s.Volume + 5.0:
            print("   AVISO: la union %d fallo (%.1f -> %.1f mm3), se omite" % (i, a.Volume, r.Volume))
            continue
        a = r
    c = a.removeSplitter()
    return c if c.isValid() and abs(c.Volume - a.Volume) < 1.0 else a


def cut(a, items):
    for s in items:
        a = a.cut(s)
    return a


def pod(d):
    """La piel desplazada d mm hacia adentro: perfil con offset 2D exacto, extremos y redondeo corridos lo mismo."""
    x0, x1 = X0 + d, X1 - d
    edges = []
    # la cadena viene en sentido horario (vista desde +X): se recorre al reves para que la cara mire hacia +X
    for s in reversed(PF["chains"]["%.2f" % d]):
        p0, p1 = V(x0, *s["p1"]), V(x0, *s["p0"])
        if s["kind"] == "line":
            edges.append(Part.LineSegment(p0, p1).toShape())
        else:
            edges.append(Part.Arc(p0, V(x0, *s["pm"]), p1).toShape())
    solid = Part.Face(Part.Wire(edges)).extrude(V(x1 - x0, 0, 0))
    assert solid.isValid() and solid.Volume > 0, "prisma invertido (d=%.2f, vol %.1f)" % (d, solid.Volume)
    return solid


def round_ends(solid, r, label):
    """Redondea el contorno de las dos caras de los extremos (planos x = cte) de un cuerpo ya cortado por la silla."""
    def ok(f):
        return (not f.isNull()) and f.isValid() and 0.6 * solid.Volume < f.Volume <= solid.Volume + 1.0

    ends = [e for e in solid.Edges if e.BoundBox.XMax - e.BoundBox.XMin < 1e-6]
    skin = [e for e in ends if e.Curve.__class__.__name__ != "Ellipse"]
    for edges, what in ((ends, "contorno completo"), (skin, "solo la piel")):
        for k in (1.0, 0.9, 1.1, 0.8, 0.7):
            try:
                f = solid.makeFillet(r * k, edges)
                if ok(f):
                    if k != 1.0 or edges is skin:
                        print("   %s: extremos redondeados R%.2f (%s)" % (label, r * k, what))
                    return f
            except Exception:      # noqa: BLE001
                pass
    raise RuntimeError("no se pudo redondear los extremos de " + label)


def inset(d, label):
    """La piel exterior corrida d mm hacia adentro (pared uniforme, tambien en el piso y en los redondeos)."""
    try:
        s = OUTER.makeOffsetShape(-d, 1e-3)
        if (not s.isNull()) and s.isValid() and 0.3 * OUTER.Volume < s.Volume < OUTER.Volume:
            return s
        print("   %s: offset invalido (vol %.0f), uso prisma + redondeo" % (label, 0 if s.isNull() else s.Volume))
    except Exception as ex:      # noqa: BLE001
        print("   %s: offset fallo (%s), uso prisma + redondeo" % (label, str(ex)[:60]))
    return round_ends(pod(d).cut(ellipse_x(GAP_ADH + d, X0 - 5, X1 + 5)), R_END - d, label)


def column(m, x0, x1, a0, a1, top, plane="z", other=None):
    """Columna vertical (eje Z del mundo) bajo un parche rectangular del plano local `plane` = top de un marco.

    plane 'z': parche x0..x1 , y a0..a1 en z = top  (placa principal)
    plane 'y': parche x0..x1 , z a0..a1 en y = top  (placa de baterias, apoyada de espalda)
    Sirve para que los apoyos de placas inclinadas bajen derecho al piso curvo y se impriman sin soporte.
    """
    if plane == "z":
        cs = [pt(m, x, y, top) for x in (x0, x1) for y in (a0, a1)]
        half = tf(box(-300, 300, -300, 300, top - 400, top), m)
    else:
        cs = [pt(m, x, top, z) for x in (x0, x1) for z in (a0, a1)]
        half = tf(box(-300, 300, top - 400, top, -300, 300), m)
    ys = [c.y for c in cs]
    col = box(x0, x1, min(ys), max(ys), -150, 80).common(half)
    if other is not None:
        col = col.common(other)
    return col


def export(shape, name, lin=0.03, ang=0.12):
    assert shape.isValid(), name + " invalido"
    b = shape.BoundBox
    print("%-15s solidos=%d  volumen=%.1f cm3  x[%.1f,%.1f] y[%.1f,%.1f] z[%.1f,%.1f]" % (
        name, len(shape.Solids), shape.Volume / 1000.0, b.XMin, b.XMax, b.YMin, b.YMax, b.ZMin, b.ZMax))
    if len(shape.Solids) > 1 and not name.startswith("tornillos"):
        for s in sorted(shape.Solids, key=lambda q: -q.Volume)[1:]:
            c = s.BoundBox
            print("    SUELTO vol=%.1f mm3 x[%.1f,%.1f] y[%.1f,%.1f] z[%.1f,%.1f]" % (
                s.Volume, c.XMin, c.XMax, c.YMin, c.YMax, c.ZMin, c.ZMax))
    shape.exportStep(os.path.join(OUT, name + ".step"))
    MeshPart.meshFromShape(Shape=shape, LinearDeflection=lin, AngularDeflection=ang, Relative=False).write(
        os.path.join(OUT, name + ".stl"))


# ----------------------------------------------------------------------------- piel
OUTER = round_ends(pod(0.0).cut(ellipse_x(GAP_ADH, X0 - 5, X1 + 5)), R_END, "exterior")       # macizo, con la silla
CAVITY = inset(WALL, "cavidad")
P_CAV = CAVITY
SHELL = OUTER.cut(CAVITY)

# ----------------------------------------------------------------------------- apoyo de impresion de la base
# Los dos filos de la silla son cantos vivos y uno queda 4 mm mas alto que el otro: sin esto la base no tiene donde
# pegarse a la cama.  Un solo plano (perfil.json -> "apoyo") trunca ambos filos y deja dos franjas planas; la pieza se
# imprime acostada sobre ese plano.  Sobre cada franja queda al menos FOOT de plastico, y sus bordes van achaflanados.
AP = PF["apoyo"]
FOOT = 2.5
CHAF = 0.8


def prism_yz(pts, x0, x1):
    """Extrusion a lo largo de X de un poligono dado en (y, z)."""
    w = Part.makePolygon([V(x0, y, z) for y, z in pts] + [V(x0, pts[0][0], pts[0][1])])
    return Part.Face(w).extrude(V(x1 - x0, 0, 0))


def below_support(shift=0.0):
    """Semiespacio bajo el plano de apoyo, corrido `shift` mm hacia arriba."""
    (ya, za), (yb, zb) = AP["a"], AP["b"]
    length = math.hypot(yb - ya, zb - za)
    uy, uz = (yb - ya) / length, (zb - za) / length
    ny, nz = -uz, uy
    p0 = (ya - 300 * uy + shift * ny, za - 300 * uz + shift * nz)
    p1 = (yb + 300 * uy + shift * ny, zb + 300 * uz + shift * nz)
    pts = [p0, p1, (p1[0], p1[1] - 400), (p0[0], p0[1] - 400)]
    s = prism_yz(pts, X0 - 5, X1 + 5)
    return s if s.Volume > 0 else prism_yz(pts[::-1], X0 - 5, X1 + 5)


def chamfer_lands(solid):
    """Chaflan en el contorno de las franjas de apoyo (evita el canto vivo y la 'pata de elefante')."""
    (ya, za), (yb, zb) = AP["a"], AP["b"]
    n = V(0, -(zb - za), yb - ya)
    n.normalize()
    p0 = V(0, ya, za)
    faces = [f for f in solid.Faces if f.Surface.__class__.__name__ == "Plane"
             and abs(abs(f.normalAt(0, 0).dot(n)) - 1) < 1e-6 and abs((f.CenterOfMass - p0).dot(n)) < 1e-4]
    assert len(faces) == 2, "se esperaban 2 franjas de apoyo, hay %d" % len(faces)
    edges, seen = [], set()
    for f in faces:
        for e in f.Edges:
            if e.hashCode() not in seen:
                seen.add(e.hashCode())
                edges.append(e)
    largos = [e for e in edges if e.Curve.__class__.__name__ == "Line" and e.Length > 20]
    for subset, what in ((edges, "contorno completo"), (largos, "solo los bordes largos")):
        try:
            c = solid.makeChamfer(CHAF, subset)
            if (not c.isNull()) and c.isValid() and 0.9 * solid.Volume < c.Volume < solid.Volume:
                print("   apoyo: 2 franjas de %.1f mm2 en total, chaflan de %.1f mm (%s)" % (
                    sum(f.Area for f in faces), CHAF, what))
                return c
        except Exception:      # noqa: BLE001
            pass
    raise RuntimeError("no se pudo achaflanar las franjas de apoyo")


BASE_OUTER = chamfer_lands(OUTER.cut(below_support(0.0)))
BASE_CAVITY = CAVITY.cut(below_support(FOOT))
with open(os.path.join(OUT, "base_apoyo.json"), "w") as fh:
    json.dump(dict(tilt_deg=AP["tilt_deg"], land_mm=AP["land"], corte_mm=AP["corte"], chaflan_mm=CHAF), fh)
print("piel: exterior %.1f cm3, cavidad %.1f cm3, cascara %.1f cm3" % (OUTER.Volume / 1e3, CAVITY.Volume / 1e3, SHELL.Volume / 1e3))
BIG = 400.0
Z_BASE = box(-BIG, BIG, -BIG, BIG, -BIG, ZS)
Z_LID = box(-BIG, BIG, -BIG, BIG, ZS, BIG)
XI0, XI1 = X0 + WALL, X1 - WALL
# agujero del conector de aire en la pared -X (Ø32 + 0,6): queda mitad en la base y mitad en la tapa
PORT = tf(cylx(PUMP_Y, PUMP_Z, DISC_R + 0.3, X0 - 3, XI0 + 3.3), M_MAIN)
print("exterior x[%.2f, %.2f] (%.1f mm) ; cavidad x[%.2f, %.2f]" % (X0, X1, X1 - X0, XI0, XI1))


# ----------------------------------------------------------------------------- BASE
def make_base():
    base = BASE_OUTER.cut(BASE_CAVITY).common(Z_BASE)
    add = []
    # --- placa principal: apoyos en zonas sin componentes por debajo (parche local, columna vertical al piso)
    for x0, x1, y0, y1 in ((10, 15, 0.6, 4.0), (55, 61, 0.6, 4.0), (82, 87.4, 20, 26),
                           (55.5, 60.5, 44, 47.2), (12.5, 17, 44, 47.2), (0.6, 4, 9, 14)):
        add.append(column(M_MAIN, x0, x1, y0, y1, 0.0))
    # --- mordazas: columna a la altura de la cara superior del PCB + repisa bajo el canto
    for cx, cy, edge in CLAMPS:
        if edge == "x":      # canto x = 0
            add.append(column(M_MAIN, cx - 3.5, -0.25, cy - 3.5, cy + 3.5, 1.5))
            add.append(column(M_MAIN, -0.25, 1.0, cy - 3.5, cy + 3.5, 0.0))
        else:                # canto y = 0
            add.append(column(M_MAIN, cx - 3.5, cx + 3.5, -5.3, -0.25, 1.5))
            add.append(column(M_MAIN, cx - 3.5, cx + 3.5, -0.25, 1.0, 0.0))
    # --- extremo +X del PCB: tope lateral y dos uñas que lo sujetan por arriba (entra inclinado bajo ellas)
    add.append(column(M_MAIN, 88.35, XI1 + 1, 21, 27, 1.5))
    add.append(column(M_MAIN, XI0 - 1, -0.35, 9, 14, 1.5))              # tope lateral en el extremo -X
    for y0, y1 in ((14, 20), (35.5, 40)):
        add.append(tf(box(87.3, XI1 + 1, y0, y1, PCB_T + 0.15, PCB_T + 1.75), M_MAIN))
    # --- cunas de la bomba (el conector de aire asoma por la pared -X: lo sostiene su propio agujero)
    for x0, x1 in ((34, 37), (74, 77)):
        add.append(tf(box(x0, x1, -24, -0.6, -60, 9.0).cut(cylx(PUMP_Y, PUMP_Z, PUMP_R + 0.2, x0 - 1, x1 + 1)), M_MAIN))
    # --- pack de baterias: apoya de espalda sobre 6 columnas; topes en el canto bajo y en los extremos
    for x0, x1 in ((1.5, 7.0), (40.0, 48.0), (81.0, 86.5)):
        for z0, z1 in ((3.0, 10.0), (20.0, 29.0)):
            add.append(column(M_BAT, x0, x1, z0, z1, BAT_Y0, plane="y"))
        stop = column(M_BAT, x0, x1, BAT_ZB - 8.0, BAT_ZB - 0.3, BAT_Y1 + 1.6, plane="y")
        add.append(stop.common(tf(box(-300, 300, -300, 300, -300, BAT_ZB - 0.3), M_BAT)))
    for x0, x1 in ((-1.3, 0.0), (88.0, 89.3)):
        add.append(column(M_BAT, x0, x1, 10.5, 21.0, BAT_Y1 + 1.6, plane="y"))
    base = fuse(base, add).common(BASE_OUTER).common(Z_BASE)

    sub = []
    for cx, cy, edge in CLAMPS:                                          # pilotos M3 autorroscante
        sub.append(tf(cylz(cx, cy, 1.25, 1.5 - 6.5, 1.6), M_MAIN))
    # --- aberturas (definidas en el marco de la placa principal)
    sub.append(tf(cylx(42.61, -2.58, 4.25, XI1 - 0.3, X1 + 3), M_MAIN))             # jack 3.5 mm de electrodos
    sub.append(tf(box(XI1 - 0.3, X1 + 3, 3.6, 16.0, -2.3, 0.2), M_MAIN))            # ranura microSD
    sub.append(PORT)                                                                 # conector de aire, a la vista
    for y0, y1 in HOOKS:                                                             # bolsillos de las pestañas +X
        sub.append(box(XI1 - 0.1, XI1 + 1.3, y0 - 0.3, y1 + 0.3, ZS - 4.5, ZS - 2.1))
    for y, z in LID_SCREWS:                                                          # paso M3 en la pared -X
        sub.append(cylx(y, z, 1.7, X0 - 1, XI0 + 0.5))
    return cut(base, sub)


# ----------------------------------------------------------------------------- TAPA
def make_lid():
    lid = SHELL.common(Z_LID)
    add = []
    # --- pestaña perimetral que entra en la base (0,2 de holgura) + refuerzo sobre la junta
    p_a = inset(WALL + 0.2, "pestana (ext)")
    p_b = inset(WALL + 1.7, "pestana (int)")
    ring_up = P_CAV.cut(p_b).common(box(-BIG, BIG, -BIG, BIG, ZS, ZS + 4.0))
    ring_dn = p_a.cut(p_b).common(box(-BIG, BIG, -BIG, BIG, ZS - 3.0, ZS))
    # el conector de aire (Ø32) llena el lobulo: ahi la pestaña se interrumpe
    # y junto al extremo de la bomba, que llega casi hasta la pared +X
    gaps = [tf(box(-20, 2.5, -24, 16, -5, 40), M_MAIN), tf(box(84.0, 95, -24, 16, -5, 40), M_MAIN)]
    add += [cut(ring_up, gaps), cut(ring_dn, gaps)]
    # --- pestañas de enganche en el extremo +X (la tapa entra inclinada y se atornilla el extremo -X)
    for y0, y1 in HOOKS:
        add.append(box(XI1 - 1.7, XI1 - 0.2, y0, y1, ZS - 4.2, ZS + 1))
        add.append(box(XI1 - 1.7, XI1 + 0.6, y0, y1, ZS, ZS + 4.0))          # raiz unida a la pared de la tapa
        add.append(box(XI1 - 0.2, XI1 + 0.9, y0, y1, ZS - 4.2, ZS - 2.5))
    # --- oreja en el extremo -X: recibe el tornillo M3 horizontal y, al cerrar, pisa el canto del PCB principal
    above_pcb = tf(box(-300, 300, -300, 300, PCB_T + 0.1, 400), M_MAIN)
    add.append(box(XI0 + 0.2, 2.4, EAR[0], EAR[1], -10, ZS + 6).common(above_pcb))
    add.append(box(XI0 - 0.5, 2.4, EAR[0], EAR[1], ZS, ZS + 6))                # raiz unida a la pared de la tapa
    # --- placa de interfaz: 2 torretas M3 + 2 ganchos en el canto opuesto, y collares guia de los botones
    for hx, hy in IF_HOLES:
        add.append(tf(cylz(hx, hy, 3.2, IF_Z1, IF_CEIL + 6), M_IF))
    for x0, x1 in ((4.0, 12.0), (66.0, 74.0)):
        add.append(tf(box(x0, x1, 37.86, 39.46, IF_Z0 - 1.1, IF_CEIL + 6), M_IF))
        add.append(tf(box(x0, x1, 36.5, 37.86, IF_Z0 - 1.1, IF_Z0), M_IF))
    for bx, by in BTNS:
        add.append(tf(cylz(bx, by, 5.5, 46.0, IF_CEIL + 1), M_IF))
    # --- aletas que sujetan la bomba
    for x0, x1 in ((38, 40), (70, 72)):
        add.append(tf(box(x0, x1, -9.0, 5.0, PUMP_Z, 70).cut(cylx(PUMP_Y, PUMP_Z, PUMP_R + 0.2, x0 - 1, x1 + 1)), M_MAIN))
    # --- torretas del cargador (cuelga de la tapa; su USB-C sale por la pared +X de la tapa)
    for hx, hy in CHG_HOLES:
        add.append(tf(cylz(hx, hy, 2.6, CHG_TOP, 70), M_MAIN))
    # --- nervios que aprietan la celda de afuera contra su porta-pilas (verticales, bajan 3 mm bajo la junta)
    cell = tf(Part.makeCylinder(BAT2[2] + 0.2, 120, V(-10, BAT2[0], BAT2[1]), V(1, 0, 0)), M_BAT)
    axis = pt(M_BAT, 0, BAT2[0], BAT2[1])
    for x0, x1 in ((16, 20), (46, 50), (72, 76)):
        add.append(box(x0, x1, axis.y - 1.5, axis.y + 5.0, axis.z, 80).cut(cell))
    print("   tapa: piel %.0f mm3, %d piezas" % (lid.Volume, len(add)))
    lid = fuse(lid, add)
    print("   tapa: unida %.0f mm3" % lid.Volume)
    lid = lid.common(OUTER)

    sub = []
    x0, x1, y0, y1, r, d = ISLAND
    sub.append(tf(rrect(x0, x1, y0, y1, r, DECK - d, DECK + 30), M_IF))              # rebaje de la interfaz
    wx0, wx1, wy0, wy1 = OLED_WIN
    sub.append(tf(box(wx0, wx1, wy0, wy1, IF_CEIL - 1, DECK + 30), M_IF))            # ventana OLED
    for lx, ly in LEDS:
        sub.append(tf(cylz(lx, ly, 2.65, IF_CEIL - 1, DECK + 30), M_IF))
    for bx, by in BTNS:
        sub.append(tf(cylz(bx, by, 4.1, 45, DECK + 30), M_IF))
    for k in range(7):                                                               # rejilla del buzzer
        a = math.radians(60 * k)
        ox, oy = (0, 0) if k == 6 else (2.6 * math.cos(a), 2.6 * math.sin(a))
        sub.append(tf(cylz(BUZ[0] + ox, BUZ[1] + oy, 0.65, IF_CEIL - 1, DECK + 30), M_IF))
    for hx, hy in IF_HOLES:                                                          # pilotos M3 interfaz
        sub.append(tf(cylz(hx, hy, 1.25, IF_Z1 - 0.1, IF_Z1 + 8.0), M_IF))
    for hx, hy in CHG_HOLES:                                                         # pilotos M2 cargador
        sub.append(tf(cylz(hx, hy, 0.85, CHG_TOP - 0.1, CHG_TOP + 6.0), M_MAIN))
    sub.append(tf(slot_x(38.81, 21.25, 12.0, 7.0, XI1 - 0.3, X1 + 3), M_MAIN))       # USB-C de carga
    sub.append(PORT)                                                                 # conector de aire, a la vista
    for y, z in LID_SCREWS:                                                          # piloto M3 en la oreja
        sub.append(cylx(y, z, 1.25, XI0 - 0.5, 2.6))
    return cut(lid, sub)


# ----------------------------------------------------------------------------- piezas menores
def make_button(bx, by):
    top = DECK + 0.6
    stem = cylz(bx, by, 3.9, BTN_TOP, top)
    ed = [e for e in stem.Edges if all(abs(v.Z - top) < 1e-6 for v in e.Vertexes)]
    stem = stem.makeFillet(0.8, ed)
    return tf(stem.fuse(cylz(bx, by, 5.2, 44.2, 45.8)).removeSplitter(), M_IF)


def make_overlay():
    x0, x1, y0, y1, r, d = ISLAND
    g = 0.15
    ov = rrect(x0 + g, x1 - g, y0 + g, y1 - g, r - g, DECK - d, DECK)
    sub = [cylz(lx, ly, 2.65, DECK - 1, DECK + 1) for lx, ly in LEDS]
    sub += [cylz(bx, by, 4.1, DECK - 1, DECK + 1) for bx, by in BTNS]
    for k in range(7):
        a = math.radians(60 * k)
        ox, oy = (0, 0) if k == 6 else (2.6 * math.cos(a), 2.6 * math.sin(a))
        sub.append(cylz(BUZ[0] + ox, BUZ[1] + oy, 0.65, DECK - 1, DECK + 1))
    return tf(cut(ov, sub), M_IF)


def make_hardware():
    """Golillas y cabezas de tornillo (referencia para el render y el chequeo de interferencias)."""
    def head(x, y, r, z0, z1, up=True):
        h = cylz(x, y, r, z0, z1)
        zr = z1 if up else z0
        ed = [e for e in h.Edges if all(abs(v.Z - zr) < 1e-6 for v in e.Vertexes)]
        h = h.makeFillet(min(0.6, (z1 - z0) * 0.45), ed)
        hexa = Part.makePolygon([V(x + 0.42 * r * math.cos(math.radians(60 * k)),
                                   y + 0.42 * r * math.sin(math.radians(60 * k)), 0) for k in range(7)])
        d = (z1 - z0) * 0.55
        sock = Part.Face(hexa).extrude(V(0, 0, d))
        sock.translate(V(0, 0, (z1 - d) if up else z0))
        return h.cut(sock)

    base_hw, lid_hw = [], []
    for cx, cy, edge in CLAMPS:
        base_hw.append(tf(cylz(cx, cy, 4.5, PCB_T, PCB_T + 0.8).cut(cylz(cx, cy, 1.6, 0, 5)), M_MAIN))
        base_hw.append(tf(head(cx, cy, 2.8, PCB_T + 0.8, PCB_T + 3.0), M_MAIN))
    for hx, hy in CHG_HOLES:
        lid_hw.append(tf(head(hx, hy, 1.9, CHG_BOT - 1.4, CHG_BOT, up=False), M_MAIN))
    for hx, hy in IF_HOLES:
        lid_hw.append(tf(head(hx, hy, 2.8, IF_Z0 - 2.2, IF_Z0, up=False), M_IF))
    for y, z in LID_SCREWS:
        h = head(0, 0, 2.8, 0, 2.2)                                   # cabeza hacia -X, sobre la pared del extremo
        h.rotate(V(0, 0, 0), V(0, 1, 0), -90)
        h.translate(V(X0, y, z))
        lid_hw.append(h)
    return Part.makeCompound(base_hw), Part.makeCompound(lid_hw)


def main():
    base = make_base()
    export(base, "base")
    lid = make_lid()
    export(lid, "tapa")
    export(make_button(*BTNS[0]), "boton_izq")
    export(make_button(*BTNS[1]), "boton_der")
    export(make_overlay(), "overlay")
    hw_base, hw_lid = make_hardware()
    export(hw_base, "tornillos_base")
    export(hw_lid, "tornillos_tapa")
    print("interferencia base-tapa: %.3f mm3" % base.common(lid).Volume)
    print("OK")


try:
    main()
except Exception:      # noqa: BLE001  (freecadcmd no muestra la traza por si solo)
    import traceback
    print("TRAZA:")
    print(traceback.format_exc())
