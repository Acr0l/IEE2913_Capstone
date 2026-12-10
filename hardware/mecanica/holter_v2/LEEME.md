# Holter V2 — caja curva, renders y video

Todo sale de los dos export de Fusion en `hardware/kicad/holter v2/` y de los `.kicad_pcb` reales
(`holter v2`, `interfaz`, `pack_baterias`). Nada se edita a mano: se regenera con `pipeline.ps1`.

- `Holter V2.3mf` es la **referencia**: placas alineadas a los ejes, ahí están medidas todas las cotas.
- `Holter V2_2.3mf` es el **layout vigente**. `match_layout.py` comprobó que son las mismas 215 piezas con cuatro
  movimientos rígidos: placa principal + neumática + cargador giradas 15°, baterías 65°, interfaz −12,5° y
  brazalete +5 mm (error de calce < 0,02 mm en todas). Si exportas un layout nuevo, basta cambiar ese archivo.

```
holter_v2/
  pipeline.ps1        etapas: modelo -> texturas -> caja -> escena -> render -> video
  scripts/            perfil y caja (FreeCAD), escena, tomas y video (Blender), chequeos
  caja/               STEP + STL de cada pieza, y caja/imprimir/ con las STL ya orientadas
  renders/previews/   vistas y video a 480p     renders/finales/   HD / 4K
  work/               intermedios (no se versionan)
```

## Qué cambié respecto del CAD

| Cambio | Por qué |
|---|---|
| `salida aire` se corre **8,5 mm hacia −X** y se agrega un **tramo de manguera de 8,5 mm** (Ø6/Ø4) | La resistencia vertical de la esquina de la placa principal atraviesa el disco (22 mm³). Es el único choque del CAD y sigue presente en el layout nuevo, porque disco y placa se mueven juntos. |

Todo lo demás queda donde lo pusiste, incluido el brazalete. Las mangueras "chocan" con bomba, válvula y sensor
porque están calzadas sobre sus boquillas (Ø4 sobre Ø5): es intencional y el chequeo lo reporta aparte.

## La caja

Una sola piel curva, extruida a lo largo del brazo, con los extremos redondeados (R8) y la silla cortada con la
elipse exacta del brazalete. La sección es una cadena de rectas y arcos tangentes (`perfil_caja.py`):

1. **lóbulo** alrededor del eje de la bomba y el conector de aire (R19,8),
2. **lomo** concéntrico con el brazalete (R99,3), tangente al lóbulo,
3. **cubierta plana** sobre la placa de interfaz, unida al lomo con un radio de 50,
4. **hombro** (R18) y **flanco** (R44) que bajan por el lado de las baterías hasta el brazalete.

Hombro y flanco se buscan automáticamente: la sección más chica que deja 1 mm de aire + 2,5 mm de pared a todo.

| | |
|---|---|
| Largo (eje del brazo) | **98,1 mm**: las paredes de los extremos quedan a 2,3–2,8 mm de los cantos cortos de la placa principal. El brazalete mide 100. |
| Ancho | 119,3 mm; envuelve unos 115° del brazalete |
| Alto | 48,9 mm sobre la cumbre del brazalete |
| Material | base 56 cm³ + tapa 51 cm³ |

- **Conector de aire a la vista**: el disco de `salida aire` atraviesa la pared del extremo −X por un agujero
  Ø32,6 (mitad en la base, mitad en la tapa) y asoma 7,2 mm. No define el largo de la caja.
- **Junta** en un plano a la altura del eje de la bomba: todo entra desde arriba.
- **Base**: placa principal sobre 6 apoyos; entra inclinada bajo 2 uñas en el extremo +X y se fija con 1 tornillo
  M3 con golilla sobre su canto. Cunas para la bomba; pack de baterías apoyado de espalda sobre 6 columnas, con
  topes. Todos los apoyos bajan verticales al piso curvo.
- **Tapa**: lleva la placa de interfaz (2 tornillos M3 + 2 ganchos) y el cargador (2 torretas M2; su USB-C sale
  por el extremo +X). Aletas que sujetan la bomba y 3 nervios que aprietan la celda de afuera.
  Cierra con 2 pestañas en el extremo +X y 1 tornillo M3 horizontal en el extremo −X, sobre una oreja que al
  cerrar además pisa el canto de la placa principal. No hay tornillos arriba.
- **Aberturas**: USB-C, jack 3,5 mm de electrodos, ranura microSD, ventana OLED, 2 LED, 2 botones con capuchón y
  rejilla del buzzer.
- **Overlay** opcional de 0,6 mm en el rebaje de la interfaz (acrílico ahumado, vinilo o impreso).

Tornillería: 1× M3×8 + golilla Ø9 (placa principal), 2× M3×8 (interfaz), 2× M2×5 (cargador), 1× M3×8 (tapa).

Impresión (`caja/imprimir/`): base acostada sobre sus dos franjas de apoyo, con soportes bajo la silla; tapa con la
cubierta plana sobre la cama y soportes bajo el lomo.

Apoyo de la base: los dos filos de la silla eran cantos vivos a distinta altura, así que un plano único los trunca
(4,7 mm de un lado y 3,1 mm del otro) y deja dos franjas planas de 91 × 4,5 mm (791 mm² sobre la cama), con chaflán de
0,8 mm en todo su contorno y 2,5 mm de plástico encima. Ese plano queda a 1,74° del plano de unión con la tapa, por lo
que el borde superior de la base se imprime con esa leve inclinación. Se ajusta con `LAND` en `perfil_caja.py` (ancho
de la franja) y `FOOT` / `CHAF` en `caja_curva.py`.

## Verificado

- `check_caja.py`: intersección booleana de **cada uno de los 215 cuerpos** contra cada pieza impresa y la
  tornillería, y de las piezas entre sí: **0 choques** (umbral 0,05 mm³). Base y tapa son sólidos cerrados únicos.
- El layout nuevo no tiene choques entre grupos (`seccion.py --choques`), aplicada la corrección del disco.
- Texturas de las PCB alineadas por taladros: 68/68 (principal), 37/37 (interfaz), 5/5 (baterías).

## Decisiones mías, a revisar

1. **El lóbulo de la bomba sobresale 7,6 mm** del costado del brazalete: la bomba ya queda más afuera que él en tu layout.
2. **La tapa cierra con un solo tornillo** (más las 2 pestañas): con la pared pegada a la placa no hay lugar para otro.
   Su oreja mide 5,4 mm de ancho, justa para un M3 autorroscante; probarla al imprimir.
3. **Sin túnel de correa**: bajo la placa principal no hay altura para pasarlo. La sujeción es por la silla.
4. **La válvula no tiene soporte propio**: cuelga de sus mangueras.
5. **La microSD queda ~4,5 mm hundida** en su ranura.
6. **Placa de interfaz**: el `.kicad_pcb` mide 108 mm (con una pestaña de 18 mm) y el modelo de Fusion 90. Usé el modelo.
7. Las **uñas** del extremo +X son un voladizo de 3 mm sin soporte: en FDM conviene bloqueador de soporte o lima.
8. Holguras de FDM: 1 mm de aire alrededor de todo, 0,35 mm en los topes de la placa, 0,2 mm en la pestaña de tapa,
   0,3 mm alrededor del conector de aire.

## No verificado

- Nada está impreso ni armado: tolerancias, flexión de pestañas y calce de autorroscantes son de diseño.
- Bomba, válvula, sensor, conector de aire y celdas son volúmenes genéricos en el CAD: si la pieza real difiere,
  cambian cunas, nervios y el agujero del conector.
- La secuencia de armado está razonada, no probada.

## Renders y video

Materiales, contenido de la pantalla (118/76 mmHg, 72 lpm) y LED encendido son dirección de arte: el CAD trae
bomba, válvula, mangueras y celdas en gris liso. La persona es el *Human Base Meshes* de Blender Studio (CC0),
escalada a 0,9 y con el brazo levemente comprimido bajo el manguito; el brazalete va ~2 cm sobre el codo.

El video son dos clips unidos: una vuelta a la electrónica, y la tapa bajando hasta cerrar mientras la cámara da
una vuelta a la caja sobre el brazalete.

```powershell
.\pipeline.ps1 -Etapa render                                      # 13 tomas a 854x480
.\pipeline.ps1 -Etapa render -Tomas final_persona -Ancho 3840 -Alto 2160 -Muestras 400 -Salida renders\finales
.\pipeline.ps1 -Etapa video -Muestras 48                          # video de vista previa a 480p
.\pipeline.ps1 -Etapa video -Ancho 1920 -Alto 1080 -Muestras 128 -Salida renders\finales
.\pipeline.ps1 -Etapa todo                                        # si cambia un 3MF o una placa
```

Requiere Blender 5.x, FreeCAD 1.0, KiCad 10 y Python con numpy, trimesh, manifold3d, shapely, opencv, pymupdf, pillow.
`work/bodies.blend` sale de
`https://download.blender.org/demo/asset-bundles/human-base-meshes/human-base-meshes-bundle-v1.4.1.zip`.
