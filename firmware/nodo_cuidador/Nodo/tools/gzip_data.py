# Script de PlatformIO (extra_scripts = pre:tools/gzip_data.py).
# Comprime cada archivo de data/ (env "banco": data_banco/) a data_gz/<nombre>.gz antes de cada build, y uploadfs sube
# data_gz/ (data_dir en platformio.ini). El servidor (serveStatic) entrega el .gz con
# "Content-Encoding: gzip" y el navegador lo descomprime solo: el dashboard baja de ~240 KB
# a ~60 KB, lo que importa con el WiFi débil. Se edita siempre data/; data_gz/ es generado.
import gzip
import os
import shutil

Import("env")  # noqa: F821 (lo define PlatformIO)

proj = env["PROJECT_DIR"]  # noqa: F821
src = os.path.join(proj, "data_banco" if env["PIOENV"] == "banco" else "data")  # noqa: F821
dst = os.path.join(proj, "data_gz")

if os.path.isdir(dst):
    shutil.rmtree(dst)
os.makedirs(dst)

total_in = total_out = 0
for name in sorted(os.listdir(src)):
    path = os.path.join(src, name)
    if not os.path.isfile(path):
        continue
    with open(path, "rb") as f:
        raw = f.read()
    # mtime=0: el mismo data/ da el mismo .gz (sin cambios espurios en la imagen LittleFS).
    comp = gzip.compress(raw, compresslevel=9, mtime=0)
    with open(os.path.join(dst, name + ".gz"), "wb") as f:
        f.write(comp)
    total_in += len(raw)
    total_out += len(comp)

print("[gzip_data] %s/ %d KB -> data_gz/ %d KB" % (os.path.basename(src), total_in // 1024, total_out // 1024))
