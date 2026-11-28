"""Cuaderno de bocetos de la presentación final: una lámina = un HTML = un PNG de 1920 x 1080.

Uso:  python build_laminas.py            (necesita Edge o Chrome; renderiza en modo headless)
Salida: laminas/NN_nombre.png  +  laminas/cuaderno.png (todas en una hoja)

El hilo y los tiempos están en ../final_guion.md; el sistema visual en ../design-system/final/MASTER.md.
Los valores que el proyecto todavía no midió se escriben "por medir": aquí no se inventa ninguna cifra.
"""
import math
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
HTML = os.path.join(HERE, "html")
OUT = os.path.join(HERE, "laminas")
BROWSERS = [r"C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe",
            r"C:\Program Files\Microsoft\Edge\Application\msedge.exe",
            r"C:\Program Files\Google\Chrome\Application\chrome.exe"]
PRODUCTO = "Holter V2"
EQUIPO = "Sebastián Lorca · Benjamín Landeta · Germán Hoffman"


def ecg_points(width, height, beats, amp=0.34, baseline=0.5):
    """Trazo de ECG sintético (solo decoración de la apertura), como puntos de una polilínea SVG."""
    pts = []
    n = width // 2
    for i in range(n + 1):
        x = i * width / n
        t = (i / n * beats) % 1.0
        y = (0.10 * math.exp(-((t - 0.20) / 0.035) ** 2) - 0.12 * math.exp(-((t - 0.365) / 0.010) ** 2)
             + 1.00 * math.exp(-((t - 0.40) / 0.012) ** 2) - 0.24 * math.exp(-((t - 0.435) / 0.011) ** 2)
             + 0.22 * math.exp(-((t - 0.66) / 0.055) ** 2))
        pts.append("%.1f,%.1f" % (x, height * baseline - y * height * amp))
    return " ".join(pts)


def img(name, alt, cls="bg", dx=0):
    """Imagen a sangre. dx la corre a la derecha: el fondo de los renders es negro, asi que no se nota el borde."""
    fade = "linear-gradient(to right, transparent 0, #000 24%)"       # disuelve el borde izquierdo de la foto corrida
    style = ' style="left:%dpx;right:auto;-webkit-mask-image:%s;mask-image:%s"' % (dx, fade, fade) if dx else ""
    return '<img class="%s" src="../assets/img/%s" alt="%s"%s>' % (cls, name, alt, style)


def rows(items, cols=None, tight=False):
    style = ' style="--cols:%s"' % cols if cols else ""
    cls = "row tight" if tight else "row"
    body = "".join('<div class="%s"%s><div class="k">%s</div><div>%s</div></div>' % (cls, style, a, b) for a, b in items)
    return '<div class="rows">%s</div>' % body


def cifra(rotulo, pre, valor, unidad, bajada, requisito, ensayo, medido, hecho=False):
    estado = '<span class="accent">%s</span>' % medido if hecho else medido
    return """
<main class="slide left gap-40">
  <p class="label">%s</p>
  <p class="num m">%s%s<span class="u">%s</span></p>
  <p class="sub">%s</p>
  <div class="foot"><span>Requisito %s · Ensayo %s</span><span>Valor medido: %s</span></div>
</main>""" % (rotulo, ('<span class="pre">%s</span>' % pre) if pre else "", valor, unidad, bajada, requisito, ensayo, estado)


SLIDES = []


def slide(name, html):
    SLIDES.append((name, html))


# ============================================================ ACTO 1 — por qué
slide("apertura", """
<main class="slide center" style="padding:0">
  <svg width="1920" height="1080" viewBox="0 0 1920 1080" role="img" aria-label="Trazo de un electrocardiograma">
    <polyline points="%s" fill="none" stroke="#F5F5F7" stroke-width="3" stroke-linejoin="round" stroke-linecap="round"/>
  </svg>
</main>""" % ecg_points(1920, 1080, 3.0))

slide("problema_cifra", """
<main class="slide center gap-40">
  <p class="num">27<span class="u">%</span></p>
  <p class="sub">Cerca de 27 de cada 100 muertes en Chile son por enfermedad cardiovascular.</p>
  <div class="foot"><span>Fuente: Encuesta Nacional de Salud, citada en el documento de requisitos</span><span></span></div>
</main>""")

slide("problema_24h", """
<main class="slide center gap-40">
  <p class="num">24<span class="u">h</span></p>
  <p class="sub">El corazón no se entiende en una consulta. Se entiende en un día completo.</p>
</main>""")

slide("problema_dos_examenes", """
<main class="slide center gap-64">
  <h1>Dos exámenes. Dos equipos.</h1>
  <div class="pair" style="max-width:1300px">
    <div><h2>Holter</h2><p class="sub" style="margin-top:16px">El ritmo, durante un día.</p></div>
    <div class="rule"></div>
    <div><h2>MAPA</h2><p class="sub" style="margin-top:16px">La presión, durante un día.</p></div>
  </div>
</main>""")

slide("problema_mercado", """
<main class="slide left gap-64">
  <h1 class="s">Lo que existe hoy</h1>
  %s
  <p class="sub" style="color:#F5F5F7">Ninguno une ECG continuo, presión ambulatoria y aviso a un cuidador.</p>
</main>""" % rows([("MUSE NX", "Ámbito hospitalario"),
                   ("KardiaMobile 6L", "Registro personal puntual"),
                   ("Contec ABPM50", "Presión ambulatoria, sin ECG"),
                   ("Wellue ER1", "Holter de ECG, sin presión")], cols="1fr 1.6fr"))

slide("camino_linea", """
<main class="slide left gap-64">
  <h1 class="s">El camino</h1>
  <div class="timeline">
    <div class="stop">Protoboard</div>
    <div class="stop">PCB v1</div>
    <div class="stop">PCB v1.5</div>
    <div class="stop">PCB v2<span>suma la IMU y el jack de electrodos</span></div>
  </div>
  <div class="counters">
    <div>61<span>commits desde el 15 de agosto</span></div>
    <div>3<span>revisiones de la placa principal</span></div>
    <div class="dim">n<span>ensayos · por contar</span></div>
    <div class="dim">n<span>horas de bitácora · por contar</span></div>
  </div>
</main>""")

slide("camino_fallas", """
<main class="slide left gap-64">
  <h1 class="s">Lo que no funcionó</h1>
  %s
</main>""" % rows([("Ganancia de 1100 en el AD8232", "Saturaba con ondas R sobre 1,4 mV. Bajó a ≈ 500."),
                   ("Regulador LM2596", "Deja de regular bajo 7,2 V. Lo reemplazó el TPS63070."),
                   ("Front-end ADS1292", "Sin stock en Chile. El diseño siguió con el AD8232.")], cols="1fr 1.5fr"))

slide("manta", """
<main class="slide bleed silhouette">
  %s
  <div class="over" style="left:160px;bottom:120px"><p class="sub" style="color:#F5F5F7">Todo eso cabe aquí.</p></div>
</main>""" % img("caja_frente.jpg", "Silueta del equipo en penumbra"))

# ============================================================ ACTO 2 — qué es
slide("revelacion", """
<main class="slide bleed">
  %s
  <div class="over" style="left:160px;top:120px"><h1 class="xl">%s</h1></div>
</main>""" % (img("final_estudio.jpg", "El equipo cerrado sobre el brazalete"), PRODUCTO))

slide("tres_cosas", """
<main class="slide left gap-24">
  <h1 class="dim">Un Holter.</h1>
  <h1 class="dim">Un monitor de presión.</h1>
  <h1 class="dim">Un aviso a quien te cuida.</h1>
</main>""")

slide("es_uno", """
<main class="slide bleed">
  %s
  <div class="over gap-24" style="left:160px;top:120px;width:640px">
    <h1>No son tres equipos.</h1><h1>Es uno.</h1>
  </div>
</main>""" % img("caja_conector.jpg", "El equipo visto desde el extremo del conector de aire", dx=330))

slide("video", """
<main class="slide bleed">
  %s
  <svg class="over" style="left:880px;top:460px" width="160" height="160" viewBox="0 0 160 160" role="img" aria-label="Reproducir video">
    <circle cx="80" cy="80" r="78" fill="none" stroke="#F5F5F7" stroke-width="3"/>
    <path d="M64 48 L116 80 L64 112 Z" fill="#F5F5F7"/>
  </svg>
  <div class="foot"><span>Video del producto · 0:14</span><span></span></div>
</main>""" % img("caja_abierta.jpg", "La tapa suspendida sobre la base con la electrónica a la vista"))

slide("en_persona", """
<main class="slide bleed">
  %s
  <div class="over" style="right:160px;top:120px;width:620px;text-align:right">
    <h1 class="s">Un día completo, puesto.</h1>
  </div>
</main>""" % img("final_persona.jpg", "El equipo montado en el brazo izquierdo, sobre el codo"))

DOTS = [(1080, 205), (929, 400), (948, 528), (1345, 455), (1150, 500), (1100, 700), (735, 600), (790, 800), (425, 690)]
NOMBRES = ["Interfaz", "Sensor de presión", "nRF52840", "Cargador", "Pack 2S", "Placa principal", "Válvula", "Bomba",
           "Conector de aire"]
slide("por_dentro", """
<main class="slide bleed">
  %s
  <div class="over" style="left:160px;top:120px">
    <h1 class="s">Por dentro</h1>
    <div class="legend" style="margin-top:40px">%s</div>
  </div>
  %s
</main>""" % (img("interior_explotado.jpg", "Vista explotada de la electrónica"),
              "".join("<div><b>%d</b>%s</div>" % (i + 1, n) for i, n in enumerate(NOMBRES)),
              "".join('<div class="dot" style="left:%dpx;top:%dpx">%d</div>' % (x, y, i + 1) for i, (x, y) in enumerate(DOTS))))

slide("placa_principal", """
<main class="slide center gap-40">
  <img class="board" src="../assets/img/principal_top_col.png" width="1430" height="780" alt="Cara superior de la placa principal, con cobre y serigrafía">
  <p class="label">Placa principal · 88 × 48 mm · PCB v2.0 Rev A</p>
</main>""")

slide("placas_interfaz_baterias", """
<main class="slide center gap-40">
  <img class="board" src="../assets/img/interfaz_vista.png" width="1400" height="436" alt="Placa de interfaz">
  <p class="label">Interfaz · 90 × 28 mm · pantalla, LED, botones y buzzer</p>
  <img class="board" src="../assets/img/bateria_top_col.png" width="760" height="352" alt="Placa del pack de baterías" style="margin-top:40px">
  <p class="label">Pack de baterías · 87 × 40 mm · 2 celdas 18650 en serie</p>
</main>""")

slide("cumple_fc", cifra("Frecuencia cardíaca", "≤", "5", "%", "de error, entre 30 y 200 latidos por minuto.",
                         "ECG-4", "VT-04", "por medir"))
slide("cumple_presion", cifra("Presión arterial", "±", "3", "mmHg", "de error después de calibrar el sensor.",
                              "PRS-3", "VT-06", "por medir"))
slide("cumple_alarma", cifra("Alarma al cuidador", "", "102", "ms", "de latencia media. El criterio es menos de 10 s.",
                             "ALM-4", "VT-LAT", "102 ms, 3,83 % de pérdida", hecho=True))
slide("cumple_autonomia", cifra("Autonomía", "≈", "52", "h", "estimadas con el presupuesto de energía. El criterio es 24 h.",
                                "de la demostración mínima, punto 2", "VT-09 y VT-17", "por medir"))

slide("caracteristicas", """
<main class="slide left gap-40">
  <h1 class="s">%s en cifras</h1>
  %s
</main>""" % (PRODUCTO, rows([("ECG", "1 derivación · 250 Hz · banda de 0,5 a 40 Hz"),
                             ("Presión", "Oscilométrica · 0 a 40 kPa · ciclo típico bajo 60 s"),
                             ("Seguridad", "Corte a 300 mmHg en tres capas: mecánica, hardware y firmware"),
                             ("Movimiento", "IMU de 6 ejes, muestreada junto al ECG"),
                             ("Registro", "microSD · ≈ 310 MB por cada 24 h · tramas con CRC"),
                             ("Enlace", "BLE hacia el nodo cuidador, con reconexión y reenvío"),
                             ("Energía", "Pack 2S de 7,4 V · 2 celdas 18650"),
                             ("Masa", "Límite de 300 g")], cols="0.5fr 2fr", tight=True)))

slide("marcador", """
<main class="slide center gap-40">
  <p class="num"><span class="dim">n</span><span class="u">/ 58</span></p>
  <p class="sub">requisitos verificados con su ensayo.</p>
  <div class="foot"><span>Cumple · Parcial · Pendiente, cada uno con su nombre</span><span>n: por completar con la matriz de trazabilidad</span></div>
</main>""")

slide("normas", """
<main class="slide left gap-64">
  <h1 class="s">Diseñado con referencia a</h1>
  %s
  <div class="foot"><span>Son referencias de diseño. El prototipo no es un dispositivo médico ni está certificado.</span><span></span></div>
</main>""" % rows([("IEC 60601-1", "Corriente de fuga al paciente de 10 µA o menos"),
                   ("IEC 60601-2-47", "Respuesta en frecuencia del ECG ambulatorio"),
                   ("ANSI/AAMI EC13", "Exactitud de la frecuencia cardíaca"),
                   ("Guía ESH", "Programa de mediciones de presión ambulatoria")], cols="0.8fr 1.8fr"))

# ============================================================ ACTO 3 — demuéstralo
PUNTOS = ["Señal cardíaca con electrónica propia y frecuencia", "Batería de 7,4 V, 24 h de registro y autonomía",
          "Filtrado analógico y digital", "Presión: calibración, bomba y válvula",
          "Registro con marca temporal y dashboard", "Nodo cuidador, pérdida de enlace y descarga",
          "Dos alarmas con confirmación", "Prototipo montado en PCB"]
slide("demo_lista", """
<main class="slide left gap-40">
  <h1 class="s">Demostración</h1>
  <div style="display:grid;grid-template-columns:1fr 1fr;column-gap:96px;width:100%%">
    <div class="rows">%s</div>
    <div class="rows">%s</div>
  </div>
</main>""" % tuple("".join('<div class="row tight" style="--cols:56px 1fr"><div class="n">%d</div><div style="color:#F5F5F7">%s</div></div>'
                           % (i + 1, PUNTOS[i]) for i in rng) for rng in (range(0, 4), range(4, 8))))

slide("demo_paso", """
<main class="slide">
  <div class="split">
    <div class="gap-40">
      <p class="label">Punto 4 de 8</p>
      <h1 class="s">Presión arterial</h1>
      %s
    </div>
    <div class="frame" style="height:680px">Dashboard en vivo<br>falta la captura</div>
  </div>
</main>""" % rows([("Qué", "Una medición completa: inflado, desinflado y estimación"),
                   ("Métrica", "Desinflado de 2 a 3 mmHg/s y error frente a una referencia"),
                   ("Evidencia", "Curva de presión y valores en pantalla")], cols="0.5fr 1.6fr", tight=True))

# ============================================================ cierre
HORAS = "".join('<span style="position:absolute;left:%.1f%%;top:100%%;margin-top:16px;transform:translateX(-50%%);white-space:nowrap">%s</span>'
                % (p, t) for p, t in ((0, "00"), (25, "06"), (50, "12"), (75, "18"), (100, "24 h")))
slide("cierre_24h", """
<main class="slide left gap-64">
  <h1 class="s">Las últimas 24 horas</h1>
  <div style="position:relative;width:100%%">
    <div class="frame" style="height:420px">Registro real de ECG y presión<br>falta: ensayo VT-17</div>
    <div class="note" style="position:absolute;left:0;right:0;top:100%%;height:0">%s</div>
  </div>
</main>""" % HORAS)

slide("una_cosa_mas", """
<main class="slide center"><h1 class="xl">Una cosa más.</h1></main>""")

slide("cierre_frase", """
<main class="slide bleed">
  %s
  <div class="over" style="left:160px;top:120px;width:700px">
    <h1 class="s">Un día completo del corazón, en un solo equipo, con alguien del otro lado.</h1>
  </div>
  <div class="foot"><span>%s</span><span>IEE2913 · 2026-2</span></div>
</main>""" % (img("caja_frente.jpg", "El equipo visto de frente, en tres cuartos", dx=420), EQUIPO))

slide("preguntas", """
<main class="slide left gap-64">
  <h1>Preguntas</h1>
  %s
</main>""" % rows([("Sebastián Lorca", "ECG e interfaz"),
                   ("Benjamín Landeta", "Presión y alimentación"),
                   ("Germán Hoffman", "Microcontrolador y nodo cuidador")], cols="1fr 1.4fr"))


PAGE = """<!doctype html>
<html lang="es">
<head>
<meta charset="utf-8">
<title>%s</title>
<link rel="stylesheet" href="../laminas.css">
</head>
<body>%s
</body>
</html>
"""


def main():
    browser = next((b for b in BROWSERS if os.path.exists(b)), None)
    if not browser:
        sys.exit("No se encontro Edge ni Chrome")
    os.makedirs(HTML, exist_ok=True)
    os.makedirs(OUT, exist_ok=True)
    pngs = []
    for i, (name, body) in enumerate(SLIDES, 1):
        stem = "%02d_%s" % (i, name)
        page = os.path.join(HTML, stem + ".html")
        with open(page, "w", encoding="utf-8", newline="\n") as f:
            f.write(PAGE % (stem, body))
        png = os.path.join(OUT, stem + ".png")
        subprocess.run([browser, "--headless=new", "--disable-gpu", "--hide-scrollbars", "--force-device-scale-factor=1",
                        "--window-size=1920,1080", "--virtual-time-budget=4000", "--default-background-color=000000ff",
                        "--screenshot=" + png, "file:///" + page.replace("\\", "/")],
                       check=True, capture_output=True, timeout=120)
        pngs.append(png)
        print(stem)
    from PIL import Image, ImageDraw, ImageFont
    cols, tw, th, pad, cap = 5, 480, 270, 16, 34
    rows_n = math.ceil(len(pngs) / cols)
    sheet = Image.new("RGB", (cols * tw + (cols + 1) * pad, rows_n * (th + cap) + pad), (22, 22, 24))
    draw = ImageDraw.Draw(sheet)
    font = ImageFont.truetype(os.path.join(HERE, "assets", "fonts", "InterTight.ttf"), 17)
    for k, p in enumerate(pngs):
        im = Image.open(p).convert("RGB")
        assert im.size == (1920, 1080), (p, im.size)
        x, y = pad + (k % cols) * (tw + pad), pad + (k // cols) * (th + cap)
        sheet.paste(im.resize((tw, th), Image.LANCZOS), (x, y))
        draw.text((x + 2, y + th + 6), os.path.basename(p)[:-4], font=font, fill=(160, 160, 166))
    sheet.save(os.path.join(OUT, "cuaderno.png"))
    print(len(pngs), "laminas ->", OUT)


if __name__ == "__main__":
    main()
