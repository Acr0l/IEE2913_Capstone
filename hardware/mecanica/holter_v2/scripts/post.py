"""Finishing pass on a render: gentle bloom on emitters/highlights, soft vignette, fine film grain.

Usage: python post.py <in.png> <out.png> [--no-grain]         one still (16-bit in, 8-bit sRGB out)
       python post.py <in_dir> <out_dir> [--no-grain]         every PNG of a frame sequence
The raw render is never modified.
"""
import sys
import os
import glob
import numpy as np
import cv2

src, dst = sys.argv[1], sys.argv[2]
GRAIN = "--no-grain" not in sys.argv


def finish(path_in, path_out, seed=7):
    im = cv2.imread(path_in, cv2.IMREAD_UNCHANGED)
    im = im[:, :, :3].astype(np.float32) / (65535.0 if im.dtype == np.uint16 else 255.0)
    h, w = im.shape[:2]
    lum = im.max(axis=2)
    mask = np.clip((lum - 0.78) / 0.22, 0, 1) ** 1.5
    hi = im * mask[:, :, None]
    bloom = 0.55 * cv2.GaussianBlur(hi, (0, 0), w * 0.004) + 0.30 * cv2.GaussianBlur(hi, (0, 0), w * 0.014) \
        + 0.15 * cv2.GaussianBlur(hi, (0, 0), w * 0.04)
    out = 1.0 - (1.0 - im) * (1.0 - 0.55 * np.clip(bloom, 0, 1))          # screen blend
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    r = np.sqrt(((xx - w / 2) / (w / 2)) ** 2 + ((yy - h / 2) / (h / 2)) ** 2) / np.sqrt(2)
    out *= (1.0 - 0.22 * np.clip(r, 0, 1) ** 2.4)[:, :, None]
    if GRAIN:
        g = np.random.default_rng(seed).normal(0.0, 1.0, (h, w)).astype(np.float32)
        g = cv2.GaussianBlur(g, (0, 0), max(0.6, w / 3840.0))
        out += (0.010 * g * (0.35 + 0.65 * (1.0 - out.mean(axis=2))))[:, :, None]
    cv2.imwrite(path_out, (np.clip(out, 0, 1) * 255.0 + 0.5).astype(np.uint8))


if os.path.isdir(src):
    os.makedirs(dst, exist_ok=True)
    files = sorted(glob.glob(os.path.join(src, "*.png")))
    for i, f in enumerate(files):
        finish(f, os.path.join(dst, os.path.basename(f)), seed=1000 + i)      # the grain changes every frame
    print("post:", len(files), "cuadros ->", dst)
else:
    finish(src, dst)
