"""Deja copias de las piezas ya orientadas para imprimir (apoyadas en z = 0) en <caja>/imprimir.

Uso: python -I orientar_impresion.py <caja_dir> <layout.json>

  base   : acostada sobre sus dos franjas de apoyo (el plano que trunca los filos de la silla); soportes bajo la silla
  tapa   : con la cubierta plana de la pantalla sobre la cama (soportes bajo el lomo curvo)
  boton  : cara visible sobre la cama, imprimir 2
  overlay: plano (o cortar en acrilico ahumado / vinilo de 0,6 mm con el mismo contorno)
"""
import sys
import os
import json
import numpy as np
import trimesh

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import layout as L  # noqa: E402

caja = sys.argv[1]
lay = L.Layout(sys.argv[2])
out = os.path.join(caja, "imprimir")
os.makedirs(out, exist_ok=True)

# the lid deck, the buttons and the overlay are flat in the interface-board frame: undo that motion, then flip
to_if = np.array(L.invert(lay.group_matrix("interfaz")))
flip = trimesh.transformations.rotation_matrix(np.pi, [1, 0, 0])
# the base lies on the plane of its two support strips, which is tilted a couple of degrees about the arm axis
apoyo = json.load(open(os.path.join(caja, "base_apoyo.json")))
level = trimesh.transformations.rotation_matrix(-np.radians(apoyo["tilt_deg"]), [1, 0, 0])

for src, dst, frames in (("base", "base_imprimir", [level]), ("tapa", "tapa_imprimir", [to_if, flip]),
                         ("boton_izq", "boton_imprimir_x2", [to_if, flip]), ("overlay", "overlay_imprimir", [to_if])):
    m = trimesh.load(os.path.join(caja, src + ".stl"))
    for f in frames:
        m.apply_transform(f)
    m.apply_translation(-m.bounds[0])
    m.export(os.path.join(out, dst + ".stl"))
    extra = ""
    if src == "base":
        # how much of the part actually touches the bed: downward-facing triangles lying on z = 0
        tri = m.triangles
        on_bed = (np.abs(tri[:, :, 2]).max(axis=1) < 0.02) & (m.face_normals[:, 2] < -0.99)
        extra = "   contacto con la cama: %.0f mm2" % m.area_faces[on_bed].sum()
    print("%-18s %6.1f x %6.1f x %5.1f mm   %.1f cm3%s" % (dst, *m.extents, m.volume / 1000.0, extra))
