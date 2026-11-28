"""Final layout = the arrangement of the Fusion file + the few corrections documented here.

The pipeline works in the *reference frame* (first export, boards axis-aligned).  A re-arranged export is described
by work/layout.json (written by match_layout.py): one rigid 4x4 per body.  Pure python so Blender, FreeCAD and the
analysis scripts can all import it.
"""
import json

# local corrections, applied in the reference frame BEFORE the group motion (mm)
FIX = {
    # the vertical resistor at the corner of the main board runs through the air-outlet disc in the CAD (22 mm3):
    # the disc slides 8.5 mm outwards along the hose axis
    "salida": (-8.5, 0.0, 0.0),
}
# hose coupling that bridges the gap left by moving the disc (same section as the hose: OD 6, ID 4); it travels
# with the hose, i.e. with the motion of group "manguera"
COUPLING = dict(axis_y=-2.0, axis_z=18.0, x0=-0.5, x1=8.0, r_out=3.0, r_in=2.0)

IDENT = [[1.0, 0, 0, 0], [0, 1.0, 0, 0], [0, 0, 1.0, 0], [0, 0, 0, 1.0]]


def matmul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def translation(t):
    return [[1.0, 0, 0, t[0]], [0, 1.0, 0, t[1]], [0, 0, 1.0, t[2]], [0, 0, 0, 1.0]]


def apply(m, p):
    return tuple(m[i][0] * p[0] + m[i][1] * p[1] + m[i][2] * p[2] + m[i][3] for i in range(3))


def rotate(m, d):
    return tuple(m[i][0] * d[0] + m[i][1] * d[1] + m[i][2] * d[2] for i in range(3))


def invert(m):
    """Inverse of a rigid 4x4."""
    r = [[m[j][i] for j in range(3)] for i in range(3)]
    t = [-sum(r[i][k] * m[k][3] for k in range(3)) for i in range(3)]
    return [r[0] + [t[0]], r[1] + [t[1]], r[2] + [t[2]], [0, 0, 0, 1.0]]


class Layout:
    def __init__(self, path=None):
        self.data = json.load(open(path)) if path else None

    def group_matrix(self, group):
        """Rigid motion of a functional group (reference frame -> final frame)."""
        if not self.data:
            return IDENT
        for b in self.data["bodies"].values():
            if b["group"] == group and b["motion"] is not None:
                return self.data["motions"][b["motion"]]["matrix"]
        return IDENT

    def body_matrix(self, ref_id, group):
        m = IDENT
        if self.data:
            b = self.data["bodies"][ref_id]
            if b["motion"] is not None:
                m = self.data["motions"][b["motion"]]["matrix"]
        if group in FIX:
            m = matmul(m, translation(FIX[group]))
        return m
