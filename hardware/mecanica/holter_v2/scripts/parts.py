"""Load the Fusion 3MF as numpy meshes and classify every body into a functional group."""
import xml.etree.ElementTree as ET
import numpy as np

C = "{http://schemas.microsoft.com/3dmanufacturing/core/2015/02}"
M = "{http://schemas.microsoft.com/3dmanufacturing/material/2015/02}"

NAMED = {"bomba": "bomba", "brazalete": "brazalete", "manguera": "manguera", "salida aire": "salida",
         "valvula": "valvula", "bateria1": "bateria", "bateria2": "bateria"}


def load(path):
    """Return {id: dict(name, v (n,3) mm, f (m,3), mn, mx)} in file order."""
    root = ET.parse(path).getroot()
    res = root.find(C + "resources")
    out = {}
    for o in res.findall(C + "object"):
        me = o.find(C + "mesh")
        if me is None:
            continue
        v = np.array([(float(a.get("x")), float(a.get("y")), float(a.get("z"))) for a in me.find(C + "vertices")])
        f = np.array([(int(t.get("v1")), int(t.get("v2")), int(t.get("v3"))) for t in me.find(C + "triangles")])
        out[o.get("id")] = dict(name=o.get("name"), v=v, f=f, mn=v.min(0), mx=v.max(0))
    return out


def group_of(oid, p):
    """Functional group of a body, from its name and where it sits in the as-drawn Fusion layout."""
    name, mn, mx = p["name"], p["mn"], p["mx"]
    if name in NAMED:
        return NAMED[name]
    if mn[1] > 54.0:            # everything behind the main board = battery board + holder + clips
        return "bateria"
    if oid == "17":             # floating module with the USB-C facing +X
        return "cargador"
    if mn[2] >= 26.0:           # upper board (display, LEDs, buttons, buzzer)
        return "interfaz"
    return "principal"          # main board with everything soldered / plugged on it


def groups(parts):
    g = {}
    for oid, p in parts.items():
        g.setdefault(group_of(oid, p), []).append(oid)
    return g
