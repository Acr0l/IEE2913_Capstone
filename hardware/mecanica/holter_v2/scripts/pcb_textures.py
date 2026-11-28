"""Build PBR textures (base colour / metallic / roughness / height) for each real KiCad board.

Usage: python pcb_textures.py <kicad_cli> <workdir> <name>=<board.kicad_pcb> ...
The board files are copied into <workdir>/kicad_<name>/ first, so the project folders are never touched.
Output: <workdir>/tex/<name>_{top,bot}_{col,met,rgh,hgt}.png + <name>.json
        (board size in mm and drill centres in the KiCad board frame: origin top-left, x right, y down).
Both faces are stored in that same un-mirrored frame so one mapping serves both.
"""
import sys
import os
import json
import shutil
import subprocess
import numpy as np
import cv2
import pymupdf as fitz
from PIL import Image

PXMM = 40.0
cli, work = sys.argv[1], sys.argv[2]
boards = dict(a.split("=", 1) for a in sys.argv[3:])
tex = os.path.join(work, "tex")
os.makedirs(tex, exist_ok=True)

LAYERS = {"cu_f": "F.Cu", "cu_b": "B.Cu", "silk_f": "F.Silkscreen", "silk_b": "B.Silkscreen",
          "mask_f": "F.Mask", "mask_b": "B.Mask", "edge": "Edge.Cuts"}


def export(pcb, layer, out):
    subprocess.run([cli, "pcb", "export", "svg", "--mode-single", "--black-and-white", "--exclude-drawing-sheet",
                    "--page-size-mode", "2", "--drill-shape-opt", "2", "-l", layer, "-o", out, pcb],
                   check=True, capture_output=True)


def raster(svg):
    page = fitz.open(svg)[0]
    z = PXMM * 25.4 / 72.0
    pm = page.get_pixmap(matrix=fitz.Matrix(z, z), colorspace=fitz.csGRAY, alpha=False)
    a = np.frombuffer(pm.samples, dtype=np.uint8).reshape(pm.height, pm.width)
    return a < 128, (page.rect.width * 25.4 / 72.0, page.rect.height * 25.4 / 72.0)


def lin(c):
    return np.array(c, dtype=np.float32)


for name, src in boards.items():
    d = os.path.join(work, "kicad_" + name)
    os.makedirs(d, exist_ok=True)
    pcb = os.path.join(d, "board.kicad_pcb")
    shutil.copyfile(src, pcb)
    L = {}
    for k, layer in LAYERS.items():
        svg = os.path.join(d, k + ".svg")
        export(pcb, layer, svg)
        L[k], size = raster(svg)
    h = min(a.shape[0] for a in L.values())
    w = min(a.shape[1] for a in L.values())
    L = {k: a[:h, :w] for k, a in L.items()}

    # drill centres: blobs of the Edge.Cuts plot that are solid discs (the outline is a thin line)
    n, lab, stats, cent = cv2.connectedComponentsWithStats(L["edge"].astype(np.uint8), connectivity=8)
    holes = []
    for i in range(1, n):
        x, y, bw, bh, area = stats[i]
        if bw < 4 or abs(bw - bh) > 3 or area < 0.6 * np.pi * (bw / 2.0) ** 2:
            continue
        holes.append((round(cent[i][0] / PXMM, 3), round(cent[i][1] / PXMM, 3), round(bw / PXMM, 2)))
    json.dump(dict(w_mm=size[0], h_mm=size[1], w=w, h=h, holes=holes), open(os.path.join(tex, name + ".json"), "w"))
    print(f"{name}: {size[0]:.2f} x {size[1]:.2f} mm, {w}x{h} px, {len(holes)} drills")

    drill = np.zeros((h, w), bool)
    for hx, hy, hd in holes:
        cv2.circle(drill.view(np.uint8), (int(hx * PXMM), int(hy * PXMM)), int(hd * PXMM / 2), 1, -1)

    for side in ("f", "b"):
        cu, silk, opening = L["cu_" + side], L["silk_" + side], L["mask_" + side]
        silk = silk & ~opening
        col = np.empty((h, w, 3), np.float32)
        col[:] = lin((0.020, 0.150, 0.070))                   # mask over laminate
        col[cu] = lin((0.045, 0.300, 0.130))                  # mask over copper
        col[opening & ~cu] = lin((0.42, 0.36, 0.20))          # bare FR4
        col[opening & cu] = lin((0.86, 0.86, 0.84))           # HASL tin
        col[silk] = lin((0.93, 0.93, 0.90))
        col[drill] = lin((0.03, 0.03, 0.03))
        met = np.zeros((h, w), np.float32)
        met[opening & cu] = 1.0
        met[drill] = 0.0
        rgh = np.full((h, w), 0.32, np.float32)
        rgh[cu & ~opening] = 0.28
        rgh[opening & cu] = 0.30
        rgh[opening & ~cu] = 0.7
        rgh[silk] = 0.62
        hgt = np.full((h, w), 0.35, np.float32)
        hgt[cu] = 0.70
        hgt[opening & cu] = 0.55
        hgt[opening & ~cu] = 0.0
        hgt[silk] += 0.25
        hgt = cv2.GaussianBlur(hgt, (0, 0), 1.2)
        tag = "top" if side == "f" else "bot"
        Image.fromarray((np.clip(col, 0, 1) * 255).astype(np.uint8)).save(os.path.join(tex, f"{name}_{tag}_col.png"))
        for nm, arr in (("met", met), ("rgh", rgh), ("hgt", hgt)):
            Image.fromarray((np.clip(arr, 0, 1) * 255).astype(np.uint8)).save(os.path.join(tex, f"{name}_{tag}_{nm}.png"))
